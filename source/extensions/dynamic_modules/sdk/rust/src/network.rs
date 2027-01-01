use crate::abi::envoy_dynamic_module_type_metrics_result;
use crate::buffer::{read_buffer_chunks, EnvoyBuffer};
use crate::{
  abi,
  bytes_to_module_buffer,
  drop_wrapped_c_void_ptr,
  ffi_export,
  new_load_shed_point,
  str_to_module_buffer,
  wrap_into_c_void_ptr,
  ClusterHostCount,
  EnvoyCounterId,
  EnvoyGaugeId,
  EnvoyHistogramId,
  EnvoyLoadShedPoint,
  NewNetworkFilterConfigFunction,
  NEW_NETWORK_FILTER_CONFIG_FUNCTION,
};
#[cfg(any(test, feature = "mock"))]
use mockall::*;
use std::num::NonZero;

/// The trait that represents the Envoy network filter configuration.
/// This is used in [`NewNetworkFilterConfigFunction`] to pass the Envoy filter configuration
/// to the dynamic module.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyNetworkFilterConfig {
  /// Define a new counter scoped to this filter config with the given name.
  fn define_counter(
    &mut self,
    name: &str,
  ) -> Result<EnvoyCounterId, envoy_dynamic_module_type_metrics_result>;

  /// Define a new gauge scoped to this filter config with the given name.
  fn define_gauge(
    &mut self,
    name: &str,
  ) -> Result<EnvoyGaugeId, envoy_dynamic_module_type_metrics_result>;

  /// Define a new histogram scoped to this filter config with the given name.
  fn define_histogram(
    &mut self,
    name: &str,
  ) -> Result<EnvoyHistogramId, envoy_dynamic_module_type_metrics_result>;

  /// Increment the counter with the given id from the config context.
  ///
  /// Unlike [`EnvoyNetworkFilter::increment_counter`], this does not require a per-connection
  /// filter and can be called outside of the connection lifecycle, for example from a scheduled
  /// background task.
  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Set the value of the gauge with the given id from the config context.
  fn set_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Increase the gauge with the given id from the config context.
  fn increase_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Decrease the gauge with the given id from the config context.
  fn decrease_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Record a value in the histogram with the given id from the config context.
  fn record_histogram_value(
    &self,
    id: EnvoyHistogramId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Create a new implementation of the [`EnvoyNetworkFilterConfigScheduler`] trait.
  ///
  /// This allows scheduling events to be delivered on the main thread.
  ///
  /// This must only be called on the main thread, e.g. during the filter config creation or from
  /// the main thread hooks. Only the returned scheduler can be used from any thread.
  fn new_config_scheduler(&self) -> impl EnvoyNetworkFilterConfigScheduler + 'static;

  /// Get a load shed point of the overload manager by name, to shed load at the module's own point
  /// of the connection processing.
  ///
  /// Returns `None` if the overload manager has no load shed point with the name or the listener
  /// of the filter bypasses the overload manager. Filters of a filter chain that FCDS delivers do
  /// not see the bypass and get the load shed point.
  fn get_load_shed_point(&self, name: &str) -> Option<Box<dyn EnvoyLoadShedPoint>>;

  /// Create a timer on the main thread. The timer is created disarmed; call
  /// [`EnvoyNetworkFilterConfigTimer::enable`] to arm it. When it fires,
  /// [`NetworkFilterConfig::on_config_timer_fired`] is called on the main thread as long as the
  /// filter configuration is still alive.
  ///
  /// This must only be called on the main thread, e.g. while the filter configuration is being
  /// created or from [`NetworkFilterConfig::on_config_timer_fired`]. Dropping the returned handle
  /// destroys the timer. See [`EnvoyNetworkFilterConfigTimer`] for the threads it may be dropped
  /// on.
  fn new_timer(&self) -> Box<dyn EnvoyNetworkFilterConfigTimer>;
}

/// The trait that represents the configuration for an Envoy network filter configuration.
/// This has one to one mapping with the [`EnvoyNetworkFilterConfig`] object.
///
/// The object is created when the corresponding Envoy network filter config is created, and it is
/// dropped when the corresponding Envoy network filter config is destroyed. Therefore, the
/// implementation is recommended to implement the [`Drop`] trait to handle the necessary cleanup.
///
/// Implementations must also be `Sync` since they are accessed from worker threads.
pub trait NetworkFilterConfig<ENF: EnvoyNetworkFilter>: Sync {
  /// This is called from a worker thread when a new TCP connection is established.
  fn new_network_filter(&self, _envoy: &mut ENF) -> Box<dyn NetworkFilter<ENF>>;

  /// This is called when the new event is scheduled via the
  /// [`EnvoyNetworkFilterConfigScheduler::commit`] for this [`NetworkFilterConfig`].
  ///
  /// * `event_id` is the ID of the event that was scheduled with
  ///   [`EnvoyNetworkFilterConfigScheduler::commit`] to distinguish multiple scheduled events.
  ///
  /// See [`EnvoyNetworkFilterConfig::new_config_scheduler`] for more details on how to use this.
  fn on_config_scheduled(&self, _event_id: u64) {}

  /// This is called on the main thread when a timer created by
  /// [`EnvoyNetworkFilterConfig::new_timer`] fires.
  ///
  /// * `envoy_config` can be used to interact with the underlying Envoy filter config object, for
  ///   example to emit the metrics defined on it or to create another timer.
  /// * `timer` is a non-owning reference to the timer that fired.
  ///
  /// The timer is one-shot: re-arm it with [`EnvoyNetworkFilterConfigTimer::enable`] for periodic
  /// behavior, or stop it with [`EnvoyNetworkFilterConfigTimer::disable`]. Use
  /// [`EnvoyNetworkFilterConfigTimer::id`] to tell which timer fired when the config owns several.
  /// The default implementation does nothing.
  fn on_config_timer_fired(
    &self,
    _envoy_config: &mut EnvoyNetworkFilterConfigImpl,
    _timer: &dyn EnvoyNetworkFilterConfigTimer,
  ) {
  }
}

/// The trait that corresponds to an Envoy network filter for each TCP connection
/// created via the [`NetworkFilterConfig::new_network_filter`] method.
///
/// All the event hooks are called on the same thread as the one that the [`NetworkFilter`] is
/// created via the [`NetworkFilterConfig::new_network_filter`] method.
///
/// Every hook takes `&self`, since Envoy can call a hook again on the same filter while an
/// earlier hook is still running. [`EnvoyNetworkFilter::close`] with an aborting close type
/// raises the connection event before it returns, so it reaches [`NetworkFilter::on_event`] from
/// inside the calling hook. [`EnvoyNetworkFilter::write`] runs the write filter chain from the
/// first filter, so it reaches [`NetworkFilter::on_write`] the same way, and a write that crosses
/// the high watermark reaches [`NetworkFilter::on_above_write_buffer_high_watermark`] as well, as
/// [`EnvoyNetworkFilter::inject_write_data`] and [`EnvoyNetworkFilter::inject_write_buffer_slice`]
/// can. Starting secure transport writes the buffered clear-text bytes first, which can run the
/// watermark hooks or close the connection and run
/// [`NetworkFilter::on_event`]. [`EnvoyNetworkFilter::set_buffer_limits`] can also run a watermark
/// hook before returning, and [`EnvoyNetworkFilter::close_with_details`] can run `on_event` when
/// it closes the connection immediately. A module keeps the state that its hooks change in a
/// [`Cell`](std::cell::Cell) or a [`RefCell`](std::cell::RefCell), and holds no borrow of that
/// state across any call that can re-enter the filter, including these connection methods, so a
/// nested hook does not find it borrowed. A conflicting `RefCell` borrow panics. The default FFI
/// trampolines log panics and return `StopIteration` for status hooks; they do not close the
/// connection. The opt-in [`CatchUnwind`](crate::CatchUnwind) wrapper also poisons the filter and
/// closes the connection for panics during status hooks, [`NetworkFilter::on_http_callout_done`],
/// [`NetworkFilter::on_scheduled`], [`NetworkFilter::on_timer_fired`] and
/// [`NetworkFilter::on_write_buffer_drained`], including panics caught by a nested hook while any
/// of these callbacks runs. Panics in watermark hooks or [`NetworkFilter::on_event`] while the
/// connection is open schedule a close through the wrapper's own [`NetworkFilter::on_scheduled`]
/// hook, so the connection closes even if no later data-path hook runs. Panic closes use `Abort`
/// and discard buffered output rather than waiting for the peer to drain it. An enclosing callback
/// that closes the connection, or a connection-close event, cancels the pending close.
pub trait NetworkFilter<ENF: EnvoyNetworkFilter> {
  /// This is called when a new TCP connection is established.
  ///
  /// This must return [`abi::envoy_dynamic_module_type_on_network_filter_data_status`] to
  /// indicate the status of the new connection processing.
  ///
  /// `StopIteration` keeps the later filters waiting. They start when the module calls
  /// [`EnvoyNetworkFilter::continue_reading`] or [`EnvoyNetworkFilter::inject_read_data`], hands a
  /// slice back with [`EnvoyNetworkFilter::inject_read_buffer_slice`], or returns `Continue`, the
  /// default, from [`NetworkFilter::on_read`]. They also start when an earlier filter continues
  /// with an empty buffer, for example after it consumed all the data, since `on_read` is not
  /// called for an empty buffer before the end of the stream.
  ///
  /// A module that waits for a decision returns `StopIteration` from `on_read` until it has the
  /// decision. When the decision arrives outside `on_read`, the module then calls
  /// `continue_reading`, since Envoy does not call `on_read` when the decision arrives. Such a
  /// module is placed first in the chain. A later filter such as the TCP proxy can keep reads
  /// disabled at least until it starts, so `on_read` may not be called while the later filters
  /// wait, and a decision that needs data from the connection may never come.
  fn on_new_connection(
    &self,
    _envoy_filter: &mut ENF,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  /// This is called when data is read from the connection (downstream -> upstream direction).
  ///
  /// The `data_length` is the total length of the read data buffer.
  /// The `end_stream` indicates whether this is the last data (half-close from downstream).
  ///
  /// This must return [`abi::envoy_dynamic_module_type_on_network_filter_data_status`] to
  /// indicate the status of the read data processing.
  ///
  /// `Continue`, the default, invokes the later filters, also when
  /// [`NetworkFilter::on_new_connection`] returned `StopIteration`. After `StopIteration`, data
  /// from the connection that the module leaves in the buffer stays there, and the next call sees
  /// it again, but there is no next call until more data or the end of the stream arrives, reads
  /// are enabled again, or an earlier filter continues or injects data. Outside this hook,
  /// [`EnvoyNetworkFilter::continue_reading`] passes the data on without waiting. Envoy does not
  /// keep data that an earlier filter injected, so the module copies what it needs of it before it
  /// returns `StopIteration`.
  fn on_read(
    &self,
    _envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  /// This is called when data is to be written to the connection (upstream -> downstream
  /// direction).
  ///
  /// The `data_length` is the total length of the write data buffer.
  /// The `end_stream` indicates whether this is the last data.
  ///
  /// This must return [`abi::envoy_dynamic_module_type_on_network_filter_data_status`] to
  /// indicate the status of the write data processing.
  fn on_write(
    &self,
    _envoy_filter: &mut ENF,
    _data_length: usize,
    _end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    abi::envoy_dynamic_module_type_on_network_filter_data_status::Continue
  }

  /// This is called when a connection event occurs.
  fn on_event(
    &self,
    _envoy_filter: &mut ENF,
    _event: abi::envoy_dynamic_module_type_network_connection_event,
  ) {
  }

  /// This is called when an HTTP callout response is received. Envoy reports a failure of a
  /// callout in flight from a later callback on the same thread.
  ///
  /// @param _callout_id is the ID of the callout returned by send_http_callout.
  /// @param _result is the result of the callout.
  /// @param _headers is the headers of the response. Empty if the callout failed.
  /// @param _body_chunks is the body chunks of the response. Empty if the callout failed.
  fn on_http_callout_done(
    &self,
    _envoy_filter: &mut ENF,
    _callout_id: u64,
    _result: abi::envoy_dynamic_module_type_http_callout_result,
    _headers: Vec<(EnvoyBuffer, EnvoyBuffer)>,
    _body_chunks: Vec<EnvoyBuffer>,
  ) {
  }

  /// This is called when the network filter is destroyed for each TCP connection.
  fn on_destroy(&self, _envoy_filter: &mut ENF) {}

  /// This is called when an event is scheduled via the [`EnvoyNetworkFilterScheduler::commit`]
  /// for this [`NetworkFilter`].
  ///
  /// * `event_id` is the ID of the event that was scheduled with
  ///   [`EnvoyNetworkFilterScheduler::commit`] to distinguish multiple scheduled events.
  ///
  /// See [`EnvoyNetworkFilter::new_scheduler`] for more details on how to use this.
  fn on_scheduled(&self, _envoy_filter: &mut ENF, _event_id: u64) {}

  /// This is called when the write buffer for the connection goes over its high watermark.
  /// This can be used to implement flow control by disabling reads when the write buffer is full.
  ///
  /// A typical implementation would call `envoy_filter.read_disable(true)` to stop reading
  /// from the downstream connection until the write buffer drains.
  fn on_above_write_buffer_high_watermark(&self, _envoy_filter: &mut ENF) {}

  /// This is called when the write buffer for the connection goes from over its high watermark
  /// to under its low watermark. This can be used to re-enable reads after flow control was
  /// applied.
  ///
  /// A typical implementation would call `envoy_filter.read_disable(false)` to resume reading
  /// from the downstream connection.
  fn on_below_write_buffer_low_watermark(&self, _envoy_filter: &mut ENF) {}

  /// This is called after a write to the transport socket leaves the connection's own write
  /// buffer empty, once [`EnvoyNetworkFilter::enable_write_buffer_drained_events`] has been called.
  /// Bytes a write filter is still holding are not in that buffer.
  ///
  /// Envoy delivers it on the worker thread from its event loop, after the write and any callback
  /// it ran inside have returned, so it never runs inside another callback of this filter. A
  /// flush from [`EnvoyNetworkFilter::start_downstream_secure_transport`] called in
  /// [`NetworkFilter::on_read`], for example, raises it only after `on_read` returns. Writes that
  /// empty the buffer before it runs raise it once.
  ///
  /// It is called only if, when it runs, the buffer is still empty and the connection is still
  /// open. So it isn't called once the connection is closing or closed (a flushing or no-flush
  /// close, a transport socket close or a peer reset), once both directions have ended, or while
  /// bytes written in the meantime are still buffered.
  ///
  /// Whether both directions have ended is judged from the end of stream this filter sees. If a
  /// read filter ahead of it stops iteration on the read that ends the stream, it can still be
  /// called once just before the connection closes.
  fn on_write_buffer_drained(&self, _envoy_filter: &mut ENF) {}

  /// This is called when a timer created by [`EnvoyNetworkFilter::new_timer`] fires. It runs on the
  /// connection's worker thread.
  ///
  /// The timer is one-shot: re-arm it with [`EnvoyNetworkFilterTimer::enable`] for periodic
  /// behavior, or stop it with [`EnvoyNetworkFilterTimer::disable`]. Use
  /// [`EnvoyNetworkFilterTimer::id`] to tell which timer fired when the filter owns several. The
  /// default implementation does nothing.
  fn on_timer_fired(&self, _envoy_filter: &mut ENF, _timer: &dyn EnvoyNetworkFilterTimer) {}
}

/// The trait that represents the Envoy network filter.
/// This is used in [`NetworkFilter`] to interact with the underlying Envoy network filter object.
#[cfg_attr(any(test, feature = "mock"), automock)]
#[allow(clippy::needless_lifetimes)] // Explicit lifetime specifiers are needed for mockall.
pub trait EnvoyNetworkFilter {
  /// Get the read buffer chunks. This is valid after the first on_read callback for the lifetime
  /// of the connection.
  fn get_read_buffer_chunks<'a>(&'a mut self) -> (Vec<EnvoyBuffer<'a>>, usize);

  /// Get the write buffer chunks. This is valid only during [`NetworkFilter::on_write`].
  fn get_write_buffer_chunks<'a>(&'a mut self) -> (Vec<EnvoyBuffer<'a>>, usize);

  /// Drain bytes from the beginning of the read buffer.
  fn drain_read_buffer(&mut self, length: usize);

  /// Drain bytes from the beginning of the write buffer.
  fn drain_write_buffer(&mut self, length: usize);

  /// Take ownership of the first slice of the read buffer. The bytes leave the buffer, as a drain
  /// of the same length would, and the returned [`EnvoyBufferSlice`] owns them until it is
  /// dropped. Call this until it returns `None` to take the whole buffer.
  ///
  /// A slice with its own storage, such as one the default socket or TLS reads into, moves
  /// without a copy. A slice backed by a buffer fragment, such as an external fragment or a read
  /// from the io_uring socket, is copied into a new slice first. Envoy chooses where one slice ends
  /// and the next begins, and the slice a take returns is the first chunk
  /// [`EnvoyNetworkFilter::get_read_buffer_chunks`] reports. Handing the slice on with
  /// [`EnvoyNetworkFilter::inject_read_buffer_slice`] or
  /// [`EnvoyNetworkFilter::inject_write_buffer_slice`] may skip the copy, and handing the bytes
  /// back any other way, such as with [`EnvoyNetworkFilter::write`] or
  /// [`EnvoyNetworkFilter::inject_read_data`], copies them.
  ///
  /// Taking bytes lowers the buffer as a drain does, so it can re-enable reading, and neither the
  /// connection's buffer limit nor a stream's memory account counts what the filter keeps, so
  /// bound it. A filter that keeps read slices can call [`EnvoyNetworkFilter::read_disable`] until
  /// it drops some. A slice keeps the whole allocation behind it, which is 16 KiB for a socket or
  /// TLS read even of one byte, whole 4 KiB pages for a copied fragment, and can be far larger than
  /// its bytes when a filter or a codec added them in one block that was partly drained since. The
  /// filter sees only the bytes, so a filter that bounds its memory closely copies the bytes it
  /// keeps out and drops the slices.
  ///
  /// This is valid wherever [`EnvoyNetworkFilter::get_read_buffer_chunks`] is.
  fn take_read_buffer_front_slice(&mut self) -> Option<EnvoyBufferSlice>;

  /// Take ownership of the first slice of the write buffer, as
  /// [`EnvoyNetworkFilter::take_read_buffer_front_slice`] does for the read buffer. The write
  /// buffer exists only during [`NetworkFilter::on_write`], so this returns `None` outside it. A
  /// take runs the slice's drain trackers as a drain does, so the codec that wrote the bytes counts
  /// them as sent, such as for its flood protection, while the filter still holds them. Kept write
  /// slices never reach the connection's write buffer either, so its high watermark does not pause
  /// the writer, and a filter that keeps them stops taking once it holds its budget, or closes the
  /// connection. Handing a slice on with [`EnvoyNetworkFilter::inject_write_buffer_slice`] or
  /// [`EnvoyNetworkFilter::inject_read_buffer_slice`] may skip the copy.
  fn take_write_buffer_front_slice(&mut self) -> Option<EnvoyBufferSlice>;

  /// Prepend data to the beginning of the read buffer.
  fn prepend_read_buffer(&mut self, data: &[u8]);

  /// Append data to the end of the read buffer.
  fn append_read_buffer(&mut self, data: &[u8]);

  /// Prepend data to the beginning of the write buffer.
  fn prepend_write_buffer(&mut self, data: &[u8]);

  /// Append data to the end of the write buffer.
  fn append_write_buffer(&mut self, data: &[u8]);

  /// Write data directly to the connection (downstream).
  fn write(&mut self, data: &[u8], end_stream: bool);

  /// Inject data into the read filter chain (after this filter). This starts the later filters if
  /// they have not started yet.
  fn inject_read_data(&mut self, data: &[u8], end_stream: bool);

  /// Inject data into the write filter chain (after this filter).
  fn inject_write_data(&mut self, data: &[u8], end_stream: bool);

  /// Hand a slice the filter took back to Envoy and inject its `range` into the read filter chain
  /// after this filter, as [`EnvoyNetworkFilter::inject_read_data`] does with its data. A slice
  /// from either take may go to either hand-back. Call it on the connection's worker thread. It is
  /// valid in any hook of the filter from [`NetworkFilter::on_new_connection`] on, while the
  /// connection is open. A call outside that window, such as from
  /// [`NetworkFilterConfig::new_network_filter`] or once the connection is no longer open,
  /// returns the slice as `Err`, so the filter still owns it. A filter that hands back in
  /// [`NetworkFilter::on_read`] what it took there returns `StopIteration`, since the bytes already
  /// went on to the later filters.
  ///
  /// `Ok` means Envoy took the slice and will free it, with the bytes outside `range`. It does not
  /// mean a later filter consumed the range, since, as with
  /// [`EnvoyNetworkFilter::inject_read_data`], bytes no filter keeps are dropped. That includes a
  /// later filter that has not started yet, which starts on this call and drops the range if it
  /// stops at its start, as the TCP proxy can until its upstream connects. `Err` gives the slice
  /// back unchanged, when `range` is not inside it or Envoy refuses it, such as outside the window
  /// above.
  ///
  /// Envoy may lend the range to its buffers without a copy and free the slice once they release
  /// the bytes, after this returns. It may copy a short range, or a small part of a large slice,
  /// and free the slice at once. Which ranges it lends may change. A later take of a lent range
  /// copies it. A lent range keeps the slice's whole allocation alive while Envoy holds it, a
  /// buffer's watermarks count only the range, and a stream's memory account counts none of it.
  /// Today, for a 16 KiB socket or TLS read slab the allocation is at most four times the range,
  /// but a slice that was partly drained before the take can pin more, which the filter cannot see.
  /// A filter that bounds its memory closely injects a copy instead. The saving ends at the next
  /// connection's write buffer, since a TLS transport socket may still copy the bytes when it
  /// writes them. An empty range injects no bytes, so the call can carry `end_stream` alone, and
  /// Envoy still frees the slice.
  ///
  /// A slice built with `EnvoyBufferSlice::new_for_test` has no Envoy slice behind it, so its
  /// range is copied through [`EnvoyNetworkFilter::inject_read_data`].
  fn inject_read_buffer_slice(
    &mut self,
    slice: EnvoyBufferSlice,
    range: std::ops::Range<usize>,
    end_stream: bool,
  ) -> Result<(), EnvoyBufferSlice>;

  /// Hand a slice the filter took back to Envoy and inject its `range` into the write filter chain
  /// after this filter, as [`EnvoyNetworkFilter::inject_read_buffer_slice`] does for the read
  /// filter chain. A lent range reaches the connection's write buffer without a copy. A filter that
  /// takes the whole write buffer in [`NetworkFilter::on_write`] and hands it back there returns
  /// `StopIteration`.
  fn inject_write_buffer_slice(
    &mut self,
    slice: EnvoyBufferSlice,
    range: std::ops::Range<usize>,
    end_stream: bool,
  ) -> Result<(), EnvoyBufferSlice>;

  /// Continue reading after returning StopIteration from [`NetworkFilter::on_new_connection`] or
  /// [`NetworkFilter::on_read`].
  fn continue_reading(&mut self);

  /// Close the connection.
  fn close(&mut self, close_type: abi::envoy_dynamic_module_type_network_connection_close_type);

  /// Get the unique connection ID.
  fn get_connection_id(&self) -> u64;

  /// Get the remote (client) address and port.
  fn get_remote_address(&self) -> (String, u32);

  /// Get the local address and port.
  fn get_local_address(&self) -> (String, u32);

  /// Check if the connection uses SSL/TLS.
  fn is_ssl(&self) -> bool;

  /// Disable or enable connection close handling for this filter.
  fn disable_close(&mut self, disabled: bool);

  /// Close the connection with termination details.
  fn close_with_details(
    &mut self,
    close_type: abi::envoy_dynamic_module_type_network_connection_close_type,
    details: &str,
  );

  /// Get the requested server name (SNI).
  /// Returns None if SNI is not available.
  fn get_requested_server_name<'a>(&'a self) -> Option<EnvoyBuffer<'a>>;

  /// Get the value of the attribute with the given ID as a string.
  ///
  /// If the attribute is not found, not supported or is the wrong type, this returns `None`.
  fn get_attribute_string<'a>(
    &'a self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<EnvoyBuffer<'a>>;

  /// Get the value of the attribute with the given ID as an integer.
  ///
  /// If the attribute is not found, not supported or is the wrong type, this returns `None`.
  fn get_attribute_int(
    &self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<i64>;

  /// Get the value of the attribute with the given ID as a boolean.
  ///
  /// If the attribute is not found, not supported or is the wrong type, this returns `None`.
  fn get_attribute_bool(
    &self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<bool>;

  /// Get the direct remote (client) address and port without considering proxy protocol.
  /// Returns None if the address is not available or not an IP address.
  fn get_direct_remote_address<'a>(&'a self) -> Option<(EnvoyBuffer<'a>, u32)>;

  /// Get the SSL URI SANs from the peer certificate.
  /// Returns an empty vector if the connection is not SSL or no URI SANs are present.
  fn get_ssl_uri_sans<'a>(&'a self) -> Vec<EnvoyBuffer<'a>>;

  /// Get the SSL DNS SANs from the peer certificate.
  /// Returns an empty vector if the connection is not SSL or no DNS SANs are present.
  fn get_ssl_dns_sans<'a>(&'a self) -> Vec<EnvoyBuffer<'a>>;

  /// Get the SSL subject from the peer certificate.
  /// Returns None if the connection is not SSL or subject is not available.
  fn get_ssl_subject<'a>(&'a self) -> Option<EnvoyBuffer<'a>>;

  /// Set the filter state with the given key and byte value.
  /// Returns true if the operation is successful.
  fn set_filter_state_bytes(&mut self, key: &[u8], value: &[u8]) -> bool;

  /// Get the filter state bytes with the given key.
  /// Returns None if the filter state is not found.
  fn get_filter_state_bytes<'a>(&'a self, key: &[u8]) -> Option<EnvoyBuffer<'a>>;

  /// Set a typed filter state value with the given key. The value is deserialized by a
  /// registered `StreamInfo::FilterState::ObjectFactory` on the Envoy side. This is useful for
  /// setting filter state objects that other Envoy filters expect to read as specific C++ types
  /// (e.g., `PerConnectionCluster` used by TCP Proxy).
  ///
  /// Returns true if the operation is successful. This can fail if no ObjectFactory is registered
  /// for the key, if deserialization fails, or if the key already exists and is read-only.
  fn set_filter_state_typed(&mut self, key: &[u8], value: &[u8]) -> bool;

  /// Get the serialized value of a typed filter state object with the given key. The object must
  /// support `serializeAsString()` on the Envoy side.
  ///
  /// Returns None if the key does not exist, the object does not support serialization, or the
  /// filter state is not accessible.
  fn get_filter_state_typed<'a>(&'a self, key: &[u8]) -> Option<EnvoyBuffer<'a>>;

  /// Set the string-typed dynamic metadata value with the given namespace and key value.
  fn set_dynamic_metadata_string(&mut self, namespace: &str, key: &str, value: &str);

  /// Set the dynamic metadata value with the given namespace and key to raw bytes.
  ///
  /// The bytes are stored as the metadata value as is, so non-UTF-8 values are preserved. Read
  /// them back with [`Self::get_dynamic_metadata_string`].
  fn set_dynamic_metadata_bytes(&mut self, namespace: &str, key: &str, value: &[u8]);

  /// Set multiple string-typed dynamic metadata entries under `namespace` in a single call.
  ///
  /// Equivalent to calling [`Self::set_dynamic_metadata_string`] once per entry but resolves the
  /// namespace and merges into the metadata struct only once. Existing entries with the same key
  /// are overwritten. Within `entries`, a later entry overwrites an earlier one with the same key.
  /// An empty `entries` is a no-op and does not create the namespace.
  fn set_dynamic_metadata_string_batch<'a>(
    &mut self,
    namespace: &'a str,
    entries: &'a [(&'a str, &'a str)],
  );

  /// Merge a serialized `google.protobuf.Struct` into a dynamic metadata namespace. Existing
  /// entries with the same key are overwritten. An empty struct is a no-op and does not create
  /// the namespace.
  ///
  /// Returns true if the struct was merged, false if the buffer does not parse as a
  /// `google.protobuf.Struct`.
  fn set_dynamic_metadata_struct(&mut self, namespace: &str, serialized_struct: &[u8]) -> bool;

  /// Set the `typed_filter_metadata` entry of a namespace from a serialized `google.protobuf.Any`,
  /// replacing an existing entry.
  ///
  /// Returns true if the entry was set, false if the buffer does not parse as a
  /// `google.protobuf.Any` with a type URL.
  fn set_dynamic_typed_metadata(&mut self, namespace: &str, serialized_any: &[u8]) -> bool;

  /// Get the string-typed dynamic metadata value with the given namespace and key value.
  /// Returns None if the metadata is not found or is the wrong type.
  fn get_dynamic_metadata_string<'a>(
    &'a self,
    namespace: &str,
    key: &str,
  ) -> Option<EnvoyBuffer<'a>>;

  /// Set the number-typed dynamic metadata value with the given namespace and key value.
  /// Returns true if the operation is successful.
  fn set_dynamic_metadata_number(&mut self, namespace: &str, key: &str, value: f64);

  /// Get the number-typed dynamic metadata value with the given namespace and key value.
  /// Returns None if the metadata is not found or is the wrong type.
  fn get_dynamic_metadata_number(&self, namespace: &str, key: &str) -> Option<f64>;

  /// Set the bool-typed dynamic metadata value with the given namespace and key value.
  fn set_dynamic_metadata_bool(&mut self, namespace: &str, key: &str, value: bool);

  /// Get the bool-typed dynamic metadata value with the given namespace and key value.
  /// Returns None if the metadata is not found or is the wrong type.
  fn get_dynamic_metadata_bool(&self, namespace: &str, key: &str) -> Option<bool>;

  /// Set an integer socket option with the given level, name, and state.
  fn set_socket_option_int(
    &mut self,
    level: i64,
    name: i64,
    state: abi::envoy_dynamic_module_type_socket_option_state,
    value: i64,
  );

  /// Set a bytes socket option with the given level, name, and state.
  fn set_socket_option_bytes(
    &mut self,
    level: i64,
    name: i64,
    state: abi::envoy_dynamic_module_type_socket_option_state,
    value: &[u8],
  );

  /// Get an integer socket option value.
  fn get_socket_option_int(
    &self,
    level: i64,
    name: i64,
    state: abi::envoy_dynamic_module_type_socket_option_state,
  ) -> Option<i64>;

  /// Get a bytes socket option value.
  fn get_socket_option_bytes(
    &self,
    level: i64,
    name: i64,
    state: abi::envoy_dynamic_module_type_socket_option_state,
  ) -> Option<Vec<u8>>;

  /// List all socket options stored on the connection.
  fn get_socket_options(&self) -> Vec<SocketOption>;

  /// Send an HTTP callout to the given cluster with the given headers and body.
  /// Multiple callouts can be made from the same filter. Different callouts can be
  /// distinguished by the returned callout id.
  ///
  /// Headers must contain the `:method`, ":path", and `host` headers.
  ///
  /// This returns the status and callout id of the callout. The id is used to
  /// distinguish different callouts made from the same filter and is generated by Envoy.
  /// The meaning of the status is:
  ///
  ///   * Success: The callout was sent successfully.
  ///   * MissingRequiredHeaders: One of the required headers is missing: `:method`, `:path`, or
  ///     `host`.
  ///   * ClusterNotFound: The cluster with the given name was not found.
  ///   * DuplicateCalloutId: The callout ID is already in use.
  ///   * CannotCreateRequest: The request could not be created. This happens when, for example,
  ///     there's no healthy upstream host in the cluster.
  ///
  /// The callout result will be delivered to the [`NetworkFilter::on_http_callout_done`] method.
  fn send_http_callout<'a>(
    &mut self,
    _cluster_name: &'a str,
    _headers: Vec<(&'a str, &'a [u8])>,
    _body: Option<&'a [u8]>,
    _timeout_milliseconds: u64,
  ) -> (
    abi::envoy_dynamic_module_type_http_callout_init_result,
    u64, // callout handle
  );

  /// Increment the counter with the given id.
  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Set the value of the gauge with the given id.
  fn set_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Increase the gauge with the given id.
  fn increase_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Decrease the gauge with the given id.
  fn decrease_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Record a value in the histogram with the given id.
  fn record_histogram_value(
    &self,
    id: EnvoyHistogramId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result>;

  /// Retrieve the host counts for a cluster by name at the given priority level.
  /// Returns None if the cluster is not found or the priority level does not exist.
  ///
  /// This is useful for implementing scale-to-zero logic or custom load balancing decisions.
  fn get_cluster_host_count(&self, cluster_name: &str, priority: u32) -> Option<ClusterHostCount>;

  /// Get the upstream host address and port if an upstream host is selected.
  /// Returns None if no upstream host is set or the address is not an IP.
  fn get_upstream_host_address<'a>(&'a self) -> Option<(EnvoyBuffer<'a>, u32)>;

  /// Get the upstream host hostname if an upstream host is selected.
  /// Returns None if no upstream host is set or hostname is empty.
  fn get_upstream_host_hostname<'a>(&'a self) -> Option<EnvoyBuffer<'a>>;

  /// Get the upstream host cluster name if an upstream host is selected.
  /// Returns None if no upstream host is set.
  fn get_upstream_host_cluster<'a>(&'a self) -> Option<EnvoyBuffer<'a>>;

  /// Check if an upstream host has been selected for this connection.
  fn has_upstream_host(&self) -> bool;

  /// Get the upstream connection ID, or `None` if not available.
  fn get_upstream_connection_id(&self) -> Option<NonZero<u64>>;

  /// Set the upstream host of the connection to `address` and `port`, as a host of the cluster
  /// `cluster_name`.
  ///
  /// A terminal filter that reaches its upstream itself, rather than through an Envoy upstream
  /// connection, reports that upstream and the outcome of the connection with the methods from this
  /// one to [`Self::add_custom_flag`], so that access logs show them as they do for the TCP proxy.
  /// They cannot set the upstream TLS information. A filter ahead of a TCP proxy should not report
  /// the upstream or the wire bytes, because the TCP proxy sets those fields itself. Envoy writes
  /// the `TcpConnectionEnd` access log when it destroys the connection soon after the close event,
  /// so the filter reports by the time it handles that event in [`NetworkFilter::on_event`].
  ///
  /// Envoy sets the host that the upstream host getters read, and the upstream host, remote address
  /// and cluster of the stream info. It also adds the host to the upstream hosts attempted, so the
  /// filter calls this once for each attempt. A host of the cluster with the same address is reused
  /// with its hostname and metadata. Otherwise Envoy creates a host without a hostname, which
  /// counts toward the transport socket match statistics of the cluster. The hosts of the cluster
  /// are not changed.
  ///
  /// Returns true if the upstream host was set, false if the cluster does not exist, `address` is
  /// not an IP address written without brackets for IPv6, `port` is above 65535 or the call is made
  /// before [`NetworkFilter::on_new_connection`].
  fn set_upstream_host(&mut self, cluster_name: &str, address: &str, port: u32) -> bool;

  /// Set the upstream cluster of the connection, for example when no host of the cluster was
  /// available. [`Self::set_upstream_host`] sets it as well.
  ///
  /// Returns true if the upstream cluster was set, false if the cluster does not exist or the call
  /// is made before [`NetworkFilter::on_new_connection`].
  fn set_upstream_cluster(&mut self, cluster_name: &str) -> bool;

  /// Set the local address of the filter's connection to the upstream.
  ///
  /// Returns true if the local address was set, false if `address` is not an IP address written
  /// without brackets for IPv6, `port` is above 65535 or the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn set_upstream_local_address(&mut self, address: &str, port: u32) -> bool;

  /// Set why the filter's connection to the upstream failed, such as a failed TLS handshake.
  ///
  /// Returns true if the reason was set, false if the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn set_upstream_transport_failure_reason(&mut self, reason: &str) -> bool;

  /// Set why the filter closed its connection to the upstream.
  ///
  /// Returns true if the reason was set, false if the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn set_upstream_local_close_reason(&mut self, reason: &str) -> bool;

  /// Set how the filter's connection to the upstream was closed, normally or by a local or remote
  /// reset.
  ///
  /// Returns true if the close type was set, false if the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn set_upstream_detected_close_type(
    &mut self,
    close_type: abi::envoy_dynamic_module_type_detected_close_type,
  ) -> bool;

  /// Set how many times the filter tried to connect to the upstream.
  ///
  /// Returns true if the attempt count was set, false if the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn set_upstream_request_attempt_count(&mut self, attempt_count: u32) -> bool;

  /// Record that an event of the filter's connection to the upstream happened now.
  /// `ConnectStart`, `ConnectComplete` and `HandshakeComplete` mark when the connection started,
  /// was established and finished its handshake, such as a TLS handshake. The other events mark the
  /// first and last bytes sent to and received from the upstream. In their declared order, the
  /// events set the access log time points `US_CX_BEG`, `US_CX_END`, `US_HS_END`, `US_TX_BEG`,
  /// `US_TX_END`, `US_RX_BEG` and `US_RX_END`. A later record of an event replaces the earlier one.
  ///
  /// Returns true if the event was recorded, false if the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn record_upstream_timing(
    &mut self,
    event: abi::envoy_dynamic_module_type_upstream_timing_event,
  ) -> bool;

  /// Add to the upstream wire bytes of the connection. Report the payload bytes without transport
  /// overhead such as TLS, as the TCP proxy counts them, and report them as they move, so that
  /// periodic access logs see them.
  ///
  /// Returns true if the bytes were added, false if the connection has no upstream bytes meter or
  /// the call is made before [`NetworkFilter::on_new_connection`].
  fn add_upstream_wire_bytes(&mut self, bytes_received: u64, bytes_sent: u64) -> bool;

  /// Add to the downstream wire bytes of the connection, creating its downstream bytes meter if
  /// there is none. Report the bytes the filter reads from and writes to the downstream, as the TCP
  /// proxy counts them, and report them as they move, so that periodic access logs see them.
  ///
  /// Returns true if the bytes were added, false if the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn add_downstream_wire_bytes(&mut self, bytes_received: u64, bytes_sent: u64) -> bool;

  /// Set a response flag of the connection, such as `UpstreamConnectionFailure` when the filter
  /// could not connect to the upstream.
  ///
  /// Returns true if the flag was set, false if the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn set_response_flag(&mut self, flag: abi::envoy_dynamic_module_type_response_flag) -> bool;

  /// Add a custom flag that marks a noteworthy event of the connection. Multiple flags are joined
  /// with commas.
  ///
  /// Returns true if the flag was added, false if `flag` is empty, contains whitespace or is the
  /// short name of a response flag, or if the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn add_custom_flag(&mut self, flag: &str) -> bool;

  /// Flush the access logs configured on the filter, using `access_log_type` as their type, for
  /// example `TcpUpstreamConnected` once the filter has connected to the upstream. The access
  /// loggers run before this returns, including a dynamic module access logger configured on the
  /// filter. A `TcpPeriodic` flush also snapshots the bytes meters, like the flushes at
  /// `access_log_flush_interval`.
  ///
  /// Returns true if `access_log_type` is `TcpUpstreamConnected` or `TcpPeriodic`, even when the
  /// filter has no access logs, false if it is another type or the call is made before
  /// [`NetworkFilter::on_new_connection`].
  fn flush_access_log(
    &mut self,
    access_log_type: abi::envoy_dynamic_module_type_access_log_type,
  ) -> bool;

  /// Signal the downstream connection to enable secure transport mode.
  /// This is done when the downstream connection's transport socket is of startTLS type.
  /// Returns true if secure transport is active on the downstream connection.
  ///
  /// Before the first switch, writing buffered clear-text bytes can run connection event and
  /// write buffer watermark hooks on the same filter and close the connection before this call
  /// returns, so the module holds no borrow of its [`RefCell`](std::cell::RefCell) state across
  /// this call. A false return means that no switch happened. See
  /// `envoy_dynamic_module_callback_network_filter_start_downstream_secure_transport`.
  fn start_downstream_secure_transport(&mut self) -> bool;

  /// Signal to the filter manager to enable secure transport mode in upstream connection.
  /// This is done when upstream connection's transport socket is of startTLS type.
  /// Returns true if secure transport is active on the upstream connection.
  ///
  /// If writing buffered clear-text bytes closes the upstream connection, the proxy can close the
  /// downstream connection and run a connection event hook on the same filter, so the module holds
  /// no borrow of its [`RefCell`](std::cell::RefCell) state across this call. A false return means
  /// that no switch happened. See
  /// `envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport`.
  fn start_upstream_secure_transport(&mut self) -> bool;

  /// Get the current state of the connection (Open, Closing, or Closed).
  fn get_connection_state(&self) -> abi::envoy_dynamic_module_type_network_connection_state;

  /// Disable or enable reading from the connection. This is the primary mechanism for
  /// implementing back-pressure in TCP filters.
  ///
  /// When reads are disabled, no more data will be read from the socket. When re-enabled,
  /// if there is data in the input buffer, it will be re-dispatched through the filter chain.
  ///
  /// Note that this function reference counts calls. For example:
  /// ```text
  /// read_disable(true);  // Disables reading
  /// read_disable(true);  // Notes the connection is blocked by two sources
  /// read_disable(false); // Notes the connection is blocked by one source
  /// read_disable(false); // Marks the connection as unblocked, so resumes reading
  /// ```
  fn read_disable(
    &mut self,
    disable: bool,
  ) -> abi::envoy_dynamic_module_type_network_read_disable_status;

  /// Check if reading is currently enabled on the connection.
  fn read_enabled(&self) -> bool;

  /// Check if half-close semantics are enabled on this connection.
  /// When half-close is enabled, reading a remote half-close will not fully close the connection.
  fn is_half_close_enabled(&self) -> bool;

  /// Enable or disable half-close semantics on the connection.
  /// When half-close is enabled, reading a remote half-close will not fully close the connection,
  /// allowing the filter to continue writing data.
  fn enable_half_close(&mut self, enabled: bool);

  /// Get the current buffer limit set on the connection.
  fn get_buffer_limit(&self) -> u32;

  /// Set a soft limit on the size of buffers for the connection.
  ///
  /// For the read buffer, this limits the bytes read prior to flushing to further stages in the
  /// processing pipeline. For the write buffer, it sets watermarks. When enough data is buffered,
  /// [`NetworkFilter::on_above_write_buffer_high_watermark`] is called. When enough data is
  /// drained, [`NetworkFilter::on_below_write_buffer_low_watermark`] is called.
  fn set_buffer_limits(&mut self, limit: u32);

  /// Check if the connection is currently above the high watermark.
  fn above_high_watermark(&self) -> bool;
  /// Get the number of bytes in the connection's own write buffer that it has not yet handed to
  /// its transport socket. Unlike the write buffer this filter sees in
  /// [`NetworkFilter::on_write`], this is the connection's buffer. Bytes a write filter is still
  /// holding, and the kernel's send buffer, are not counted.
  /// None if the connection doesn't report it, such as a QUIC connection, or once it has closed,
  /// which discards whatever was unwritten.
  fn get_connection_write_buffer_length(&self) -> Option<u64>;
  /// Ask Envoy to call [`NetworkFilter::on_write_buffer_drained`] after writes to the transport
  /// socket leave the connection's write buffer empty. Calling it again has no further
  /// effect. A buffer that is already empty raises no event, so check
  /// [`EnvoyNetworkFilter::get_connection_write_buffer_length`] after enabling. Returns false if
  /// the connection doesn't report its write buffer, such as a QUIC connection, or has closed.
  fn enable_write_buffer_drained_events(&mut self) -> bool;

  /// Create a new implementation of the [`EnvoyNetworkFilterScheduler`] trait.
  ///
  /// This must only be called on the worker thread that processes the connection, i.e. from within
  /// the network filter callbacks. Only the returned scheduler can be used from any thread.
  ///
  /// ## Example Usage
  ///
  /// ```
  /// use envoy_proxy_dynamic_modules_rust_sdk::*;
  /// use std::thread;
  ///
  /// struct TestFilter;
  /// impl<ENF: EnvoyNetworkFilter> NetworkFilter<ENF> for TestFilter {
  ///   fn on_new_connection(
  ///     &self,
  ///     envoy_filter: &mut ENF,
  ///   ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
  ///     let scheduler = envoy_filter.new_scheduler();
  ///     let _ = std::thread::spawn(move || {
  ///       // Do some work in a separate thread.
  ///       // ...
  ///       // Then schedule the event to continue processing.
  ///       scheduler.commit(123);
  ///     });
  ///     abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
  ///   }
  ///
  ///   fn on_scheduled(&self, _envoy_filter: &mut ENF, event_id: u64) {
  ///     // Handle the scheduled event.
  ///     assert_eq!(event_id, 123);
  ///   }
  /// }
  /// ```
  fn new_scheduler(&self) -> impl EnvoyNetworkFilterScheduler + 'static;

  /// Get the index of the current worker thread.
  fn get_worker_index(&self) -> u32;

  /// Create a timer on the connection's worker thread. The timer is created disarmed; call
  /// [`EnvoyNetworkFilterTimer::enable`] to arm it. When it fires,
  /// [`NetworkFilter::on_timer_fired`] is called on this same worker thread.
  ///
  /// Dropping the returned handle destroys the timer, which must happen on the worker thread. A
  /// timer that outlives the filter is disarmed by Envoy and never fires.
  ///
  /// Returns `None` if the filter has been destroyed or its connection is not set up yet.
  fn new_timer(&self) -> Option<Box<dyn EnvoyNetworkFilterTimer>>;
}

/// A timer handle, created via [`EnvoyNetworkFilter::new_timer`].
///
/// The timer runs on the connection's worker thread and fires by calling
/// [`NetworkFilter::on_timer_fired`]. All methods, including dropping the owning handle, must be
/// called on that worker thread, since the underlying Envoy timer deregisters from the worker
/// dispatcher when destroyed.
///
/// The owning handle returned by `new_timer` destroys the underlying Envoy timer when dropped. The
/// non-owning reference passed to [`NetworkFilter::on_timer_fired`] does not. If the filter drops
/// the owning handle from inside `on_timer_fired`, Envoy defers the destruction until the hook
/// returns, so the reference stays usable until then. Each timer has a unique
/// [`id`](EnvoyNetworkFilterTimer::id) stable for its lifetime.
///
/// The handle is deliberately not `Send`: it must stay on the connection's worker thread.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyNetworkFilterTimer {
  /// Returns a unique opaque identifier for this timer, stable for its lifetime. Lets a module with
  /// multiple timers identify which one fired in [`NetworkFilter::on_timer_fired`].
  fn id(&self) -> usize;

  /// Enable the timer with the given delay. If already enabled, it is reset to the new delay. A
  /// delay beyond what fits in `u64` milliseconds saturates, and Envoy clamps delays longer than
  /// 365 days. Once the filter has been destroyed this has no effect.
  fn enable(&self, delay: std::time::Duration);

  /// Disable the timer without destroying it. It can be re-enabled later.
  fn disable(&self);

  /// Check whether the timer is currently armed. It is always `false` once the filter has been
  /// destroyed.
  fn enabled(&self) -> bool;
}

/// This represents a thread-safe object that can be used to schedule a generic event to the
/// Envoy network filter on the worker thread where the network filter is running.
///
/// The scheduler is created by the [`EnvoyNetworkFilter::new_scheduler`] method. When calling
/// [`EnvoyNetworkFilterScheduler::commit`] with an event id, eventually
/// [`NetworkFilter::on_scheduled`] is called with the same event id on the worker thread where the
/// network filter is running, IF the filter is still alive by the time the event is committed.
///
/// Since this is primarily designed to be used from a different thread than the one
/// where the [`NetworkFilter`] instance was created, it is marked as `Send` so that
/// the [`Box<dyn EnvoyNetworkFilterScheduler>`] can be sent across threads.
///
/// It is also safe to be called concurrently, so it is marked as `Sync` as well.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyNetworkFilterScheduler: Send + Sync {
  /// Commit the scheduled event to the worker thread where [`NetworkFilter`] is running.
  ///
  /// It accepts an `event_id` which can be used to distinguish different events
  /// scheduled by the same filter. The `event_id` can be any value.
  ///
  /// Once this is called, [`NetworkFilter::on_scheduled`] will be called with
  /// the same `event_id` on the worker thread where the filter is running IF
  /// by the time the event is committed, the filter is still alive.
  ///
  /// This is safe to call from any thread and is a no-op once the filter has been destroyed. The
  /// module must join or quiesce any thread that may call this before worker shutdown so a
  /// scheduled event cannot race the worker dispatcher teardown.
  fn commit(&self, event_id: u64);
}

/// This implements the [`EnvoyNetworkFilterScheduler`] trait with the given raw pointer to the
/// Envoy network filter scheduler object.
struct EnvoyNetworkFilterSchedulerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_network_filter_scheduler_module_ptr,
}

unsafe impl Send for EnvoyNetworkFilterSchedulerImpl {}
unsafe impl Sync for EnvoyNetworkFilterSchedulerImpl {}

impl Drop for EnvoyNetworkFilterSchedulerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_scheduler_delete(self.raw_ptr);
    }
  }
}

impl EnvoyNetworkFilterScheduler for EnvoyNetworkFilterSchedulerImpl {
  fn commit(&self, event_id: u64) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_scheduler_commit(self.raw_ptr, event_id);
    }
  }
}

/// Converts a delay to whole milliseconds, saturating at `u64::MAX` instead of truncating.
fn saturating_millis(delay: std::time::Duration) -> u64 {
  u64::try_from(delay.as_millis()).unwrap_or(u64::MAX)
}

/// Owning implementation of [`EnvoyNetworkFilterConfigTimer`]. Calls `config_timer_delete` on
/// drop.
struct EnvoyNetworkFilterConfigTimerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_network_filter_config_timer_module_ptr,
}

// SAFETY: The raw pointer is only used to call the Envoy callbacks, which are main thread only
// except for the delete, which Envoy posts to the main thread when called from a worker.
unsafe impl Send for EnvoyNetworkFilterConfigTimerImpl {}
unsafe impl Sync for EnvoyNetworkFilterConfigTimerImpl {}

impl Drop for EnvoyNetworkFilterConfigTimerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_timer_delete(self.raw_ptr);
    }
  }
}

impl EnvoyNetworkFilterConfigTimer for EnvoyNetworkFilterConfigTimerImpl {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: std::time::Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_timer_enable(
        self.raw_ptr,
        saturating_millis(delay),
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_config_timer_enabled(self.raw_ptr) }
  }
}

/// Non-owning reference to a config timer, used in the
/// [`NetworkFilterConfig::on_config_timer_fired`] callback. Does NOT call `config_timer_delete` on
/// drop.
struct EnvoyNetworkFilterConfigTimerRef {
  raw_ptr: abi::envoy_dynamic_module_type_network_filter_config_timer_module_ptr,
}

// SAFETY: The reference is only used on the main thread inside the fired hook.
unsafe impl Send for EnvoyNetworkFilterConfigTimerRef {}
unsafe impl Sync for EnvoyNetworkFilterConfigTimerRef {}

impl EnvoyNetworkFilterConfigTimer for EnvoyNetworkFilterConfigTimerRef {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: std::time::Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_timer_enable(
        self.raw_ptr,
        saturating_millis(delay),
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_config_timer_enabled(self.raw_ptr) }
  }
}

impl EnvoyNetworkFilterConfigTimer for Box<dyn EnvoyNetworkFilterConfigTimer> {
  fn id(&self) -> usize {
    (**self).id()
  }

  fn enable(&self, delay: std::time::Duration) {
    (**self).enable(delay);
  }

  fn disable(&self) {
    (**self).disable();
  }

  fn enabled(&self) -> bool {
    (**self).enabled()
  }
}

/// Owning implementation of [`EnvoyNetworkFilterTimer`]. Calls `timer_delete` on drop.
struct EnvoyNetworkFilterTimerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_network_filter_timer_module_ptr,
}

impl Drop for EnvoyNetworkFilterTimerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_timer_delete(self.raw_ptr);
    }
  }
}

impl EnvoyNetworkFilterTimer for EnvoyNetworkFilterTimerImpl {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: std::time::Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_timer_enable(
        self.raw_ptr,
        saturating_millis(delay),
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_timer_enabled(self.raw_ptr) }
  }
}

/// Non-owning reference to a timer, used in the [`NetworkFilter::on_timer_fired`] callback. Does
/// NOT call `timer_delete` on drop.
struct EnvoyNetworkFilterTimerRef {
  raw_ptr: abi::envoy_dynamic_module_type_network_filter_timer_module_ptr,
}

impl EnvoyNetworkFilterTimer for EnvoyNetworkFilterTimerRef {
  fn id(&self) -> usize {
    self.raw_ptr as usize
  }

  fn enable(&self, delay: std::time::Duration) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_timer_enable(
        self.raw_ptr,
        saturating_millis(delay),
      );
    }
  }

  fn disable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_timer_disable(self.raw_ptr);
    }
  }

  fn enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_timer_enabled(self.raw_ptr) }
  }
}

impl EnvoyNetworkFilterTimer for Box<dyn EnvoyNetworkFilterTimer> {
  fn id(&self) -> usize {
    (**self).id()
  }

  fn enable(&self, delay: std::time::Duration) {
    (**self).enable(delay);
  }

  fn disable(&self) {
    (**self).disable();
  }

  fn enabled(&self) -> bool {
    (**self).enabled()
  }
}

// Box<dyn EnvoyNetworkFilterScheduler> is returned by mockall, so we need to implement
// EnvoyNetworkFilterScheduler for it as well.
impl EnvoyNetworkFilterScheduler for Box<dyn EnvoyNetworkFilterScheduler> {
  fn commit(&self, event_id: u64) {
    (**self).commit(event_id);
  }
}

/// A timer handle on the main thread event loop, created via
/// [`EnvoyNetworkFilterConfig::new_timer`].
///
/// The timer fires by calling [`NetworkFilterConfig::on_config_timer_fired`]. `enable`, `disable`
/// and `enabled` must be called on the main thread, e.g. from that hook. The handle is `Send +
/// Sync` only so it can be stored in a [`NetworkFilterConfig`], which worker threads share. Calling
/// these methods from a worker thread, e.g. in [`NetworkFilterConfig::new_network_filter`], is an
/// Envoy bug: it aborts debug builds and does nothing in release builds.
///
/// Dropping the owning handle destroys the underlying Envoy timer. Drop it only on a thread Envoy
/// created, the main thread or a worker thread. From a worker thread, Envoy posts the destruction
/// to the main thread. A fire that hasn't started when the handle is dropped never reaches the
/// hook, even before that destruction runs, while one already under way may still call it once.
/// Never drop it on a thread the module spawned, since that thread can outlive Envoy's main thread
/// dispatcher.
///
/// The non-owning reference passed to [`NetworkFilterConfig::on_config_timer_fired`] does not
/// destroy the timer. If the config drops the owning handle from inside that hook, Envoy defers the
/// destruction until the hook returns, so the reference stays usable until then. Each timer has a
/// unique [`id`](EnvoyNetworkFilterConfigTimer::id) stable for its lifetime.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyNetworkFilterConfigTimer: Send + Sync {
  /// Returns a unique opaque identifier for this timer, stable for its lifetime. Lets a config with
  /// multiple timers identify which one fired in [`NetworkFilterConfig::on_config_timer_fired`].
  fn id(&self) -> usize;

  /// Enable the timer with the given delay. If already enabled, it is reset to the new delay. A
  /// delay beyond what fits in `u64` milliseconds saturates, and Envoy clamps delays longer than
  /// 365 days. Once the filter configuration has been destroyed this has no effect.
  fn enable(&self, delay: std::time::Duration);

  /// Disable the timer without destroying it. It can be re-enabled later.
  fn disable(&self);

  /// Check whether the timer is currently armed. It is always `false` once the filter
  /// configuration has been destroyed.
  fn enabled(&self) -> bool;
}

/// This represents a thread-safe object that can be used to schedule a generic event to the
/// Envoy network filter config on the main thread.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyNetworkFilterConfigScheduler: Send + Sync {
  /// Commit the scheduled event to the main thread.
  fn commit(&self, event_id: u64);
}

/// This implements the [`EnvoyNetworkFilterConfigScheduler`] trait.
struct EnvoyNetworkFilterConfigSchedulerImpl {
  raw_ptr: abi::envoy_dynamic_module_type_network_filter_config_scheduler_module_ptr,
}

unsafe impl Send for EnvoyNetworkFilterConfigSchedulerImpl {}
unsafe impl Sync for EnvoyNetworkFilterConfigSchedulerImpl {}

impl Drop for EnvoyNetworkFilterConfigSchedulerImpl {
  fn drop(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_scheduler_delete(self.raw_ptr);
    }
  }
}

impl EnvoyNetworkFilterConfigScheduler for EnvoyNetworkFilterConfigSchedulerImpl {
  fn commit(&self, event_id: u64) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_scheduler_commit(
        self.raw_ptr,
        event_id,
      );
    }
  }
}

// Box<dyn EnvoyNetworkFilterConfigScheduler> is returned by mockall, so we need to implement
// EnvoyNetworkFilterConfigScheduler for it as well.
impl EnvoyNetworkFilterConfigScheduler for Box<dyn EnvoyNetworkFilterConfigScheduler> {
  fn commit(&self, event_id: u64) {
    (**self).commit(event_id);
  }
}

pub enum SocketOptionValue {
  Int(i64),
  Bytes(Vec<u8>),
}

pub struct SocketOption {
  pub level: i64,
  pub name: i64,
  pub state: abi::envoy_dynamic_module_type_socket_option_state,
  pub value: SocketOptionValue,
}

/// The implementation of [`EnvoyNetworkFilterConfig`] for the Envoy network filter configuration.
pub struct EnvoyNetworkFilterConfigImpl {
  pub(crate) raw: abi::envoy_dynamic_module_type_network_filter_config_envoy_ptr,
}

impl EnvoyNetworkFilterConfigImpl {
  pub fn new(raw: abi::envoy_dynamic_module_type_network_filter_config_envoy_ptr) -> Self {
    Self { raw }
  }
}

impl EnvoyNetworkFilterConfig for EnvoyNetworkFilterConfigImpl {
  fn define_counter(
    &mut self,
    name: &str,
  ) -> Result<EnvoyCounterId, envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_define_counter(
        self.raw,
        str_to_module_buffer(name),
        &mut id,
      )
    })?;
    Ok(EnvoyCounterId(id))
  }

  fn define_gauge(
    &mut self,
    name: &str,
  ) -> Result<EnvoyGaugeId, envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_define_gauge(
        self.raw,
        str_to_module_buffer(name),
        &mut id,
      )
    })?;
    Ok(EnvoyGaugeId(id))
  }

  fn define_histogram(
    &mut self,
    name: &str,
  ) -> Result<EnvoyHistogramId, envoy_dynamic_module_type_metrics_result> {
    let mut id: usize = 0;
    Result::from(unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_define_histogram(
        self.raw,
        str_to_module_buffer(name),
        &mut id,
      )
    })?;
    Ok(EnvoyHistogramId(id))
  }

  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyCounterId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_increment_counter(
        self.raw, id, value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn set_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_set_gauge(self.raw, id, value)
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn increase_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_increment_gauge(self.raw, id, value)
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn decrease_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_decrement_gauge(self.raw, id, value)
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn record_histogram_value(
    &self,
    id: EnvoyHistogramId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyHistogramId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_record_histogram_value(
        self.raw, id, value,
      )
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn new_config_scheduler(&self) -> impl EnvoyNetworkFilterConfigScheduler + 'static {
    unsafe {
      let scheduler_ptr =
        abi::envoy_dynamic_module_callback_network_filter_config_scheduler_new(self.raw);
      EnvoyNetworkFilterConfigSchedulerImpl {
        raw_ptr: scheduler_ptr,
      }
    }
  }

  fn new_timer(&self) -> Box<dyn EnvoyNetworkFilterConfigTimer> {
    let raw_ptr =
      unsafe { abi::envoy_dynamic_module_callback_network_filter_config_timer_new(self.raw) };
    Box::new(EnvoyNetworkFilterConfigTimerImpl { raw_ptr })
  }

  fn get_load_shed_point(&self, name: &str) -> Option<Box<dyn EnvoyLoadShedPoint>> {
    new_load_shed_point(unsafe {
      abi::envoy_dynamic_module_callback_network_filter_config_get_load_shed_point(
        self.raw,
        str_to_module_buffer(name),
      )
    })
  }
}

/// A slice of bytes taken out of a network filter's read or write buffer with
/// [`EnvoyNetworkFilter::take_read_buffer_front_slice`] or
/// [`EnvoyNetworkFilter::take_write_buffer_front_slice`]. Envoy allocated it, and the module owns
/// it, so dropping it returns the memory to Envoy. Passing it to
/// [`EnvoyNetworkFilter::inject_read_buffer_slice`] or
/// [`EnvoyNetworkFilter::inject_write_buffer_slice`] hands it back to Envoy instead, unless the
/// call returns it as `Err`.
///
/// It refers to nothing else of Envoy's, so it can outlive the filter and its connection, and it
/// can be sent to and dropped on any thread.
pub struct EnvoyBufferSlice {
  raw: abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
  data: *mut u8,
  length: usize,
  // Chosen where the slice is built, so only a slice from Envoy names the Envoy delete symbol and
  // a module's tests that build one with `new_for_test` link without Envoy.
  release: unsafe fn(&mut EnvoyBufferSlice),
}

/// Frees a slice Envoy handed over.
///
/// # Safety
/// `slice.raw` is a slice Envoy returned from a take callback that nothing has deleted yet.
unsafe fn release_envoy_slice(slice: &mut EnvoyBufferSlice) {
  unsafe { abi::envoy_dynamic_module_callback_network_filter_buffer_slice_delete(slice.raw) }
}

/// Frees the bytes `EnvoyBufferSlice::new_for_test` leaked.
///
/// # Safety
/// `slice.data` and `slice.length` describe the boxed slice `new_for_test` leaked.
#[cfg(any(test, feature = "mock"))]
unsafe fn release_test_slice(slice: &mut EnvoyBufferSlice) {
  drop(unsafe { Box::from_raw(std::ptr::slice_from_raw_parts_mut(slice.data, slice.length)) });
}

// SAFETY: Envoy hands over a slice whose drain trackers have run and whose memory account has been
// credited, so the slice is plain heap memory that only this value refers to, and
// `envoy_dynamic_module_callback_network_filter_buffer_slice_delete` may run on any thread.
unsafe impl Send for EnvoyBufferSlice {}
// SAFETY: A shared reference only reads the bytes, which nothing else writes.
unsafe impl Sync for EnvoyBufferSlice {}

impl EnvoyBufferSlice {
  /// Wraps a slice Envoy returned from a take callback, or returns `None` for a null slice.
  ///
  /// # Safety
  /// A non-null `raw` is a slice a take callback returned that nothing has deleted yet, and `data`
  /// describes that slice's bytes. The returned value deletes `raw` when it is dropped.
  pub(crate) unsafe fn from_raw(
    raw: abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
    data: abi::envoy_dynamic_module_type_network_filter_buffer_slice_data,
  ) -> Option<Self> {
    if raw.is_null() {
      return None;
    }
    Some(Self {
      raw,
      data: data.ptr as *mut u8,
      length: data.length,
      release: release_envoy_slice,
    })
  }

  /// Builds a slice that owns `bytes` instead of Envoy memory, so a test can return one from a
  /// mocked [`EnvoyNetworkFilter::take_read_buffer_front_slice`]. Dropping it frees `bytes`.
  #[cfg(any(test, feature = "mock"))]
  pub fn new_for_test(bytes: Vec<u8>) -> Self {
    let bytes = Box::into_raw(bytes.into_boxed_slice());
    Self {
      raw: std::ptr::null_mut(),
      data: bytes as *mut u8,
      length: bytes.len(),
      release: release_test_slice,
    }
  }

  /// Gives `range` of this slice to `inject_slice`, which returns true once Envoy owns the slice,
  /// and returns the slice if `range` is not inside it or `inject_slice` returns false. A slice
  /// built with `new_for_test` has nothing for Envoy to take, so `inject_copy` gets its range and
  /// the slice is dropped.
  fn hand_back(
    self,
    range: std::ops::Range<usize>,
    inject_slice: impl FnOnce(
      abi::envoy_dynamic_module_type_network_filter_buffer_slice_module_ptr,
      usize,
      usize,
    ) -> bool,
    inject_copy: impl FnOnce(&[u8]),
  ) -> Result<(), Self> {
    if self.get(range.clone()).is_none() {
      return Err(self);
    }
    if self.raw.is_null() {
      inject_copy(&self[range]);
      return Ok(());
    }
    if !inject_slice(self.raw, range.start, range.len()) {
      return Err(self);
    }
    // Envoy owns the slice now and frees it, so dropping this value would free it twice.
    std::mem::forget(self);
    Ok(())
  }
}

impl std::ops::Deref for EnvoyBufferSlice {
  type Target = [u8];

  fn deref(&self) -> &[u8] {
    // Not `ffi_helpers::slice_from_raw_or_empty`, which logs through Envoy, so a module's tests
    // that read a `new_for_test` slice would fail to link without Envoy.
    if self.data.is_null() || self.length == 0 {
      return &[];
    }
    // SAFETY: `length` bytes at `data` stay alive until `release` runs in `drop`, whether Envoy or
    // `new_for_test` allocated them.
    unsafe { std::slice::from_raw_parts(self.data, self.length) }
  }
}

impl std::ops::DerefMut for EnvoyBufferSlice {
  fn deref_mut(&mut self) -> &mut [u8] {
    if self.data.is_null() || self.length == 0 {
      return &mut [];
    }
    // SAFETY: The bytes stay alive as `Deref` states. They are writable and nothing but this value
    // refers to them, as the `Send` impl states, and `&mut self` makes this the only reference.
    unsafe { std::slice::from_raw_parts_mut(self.data, self.length) }
  }
}

impl AsRef<[u8]> for EnvoyBufferSlice {
  fn as_ref(&self) -> &[u8] {
    self
  }
}

impl AsMut<[u8]> for EnvoyBufferSlice {
  fn as_mut(&mut self) -> &mut [u8] {
    self
  }
}

impl std::fmt::Debug for EnvoyBufferSlice {
  fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
    f.debug_struct("EnvoyBufferSlice")
      .field("length", &self.length)
      .finish()
  }
}

impl Drop for EnvoyBufferSlice {
  fn drop(&mut self) {
    // SAFETY: `release` matches how this slice was built, and drop runs it exactly once.
    unsafe { (self.release)(self) }
  }
}

/// The implementation of [`EnvoyNetworkFilter`] for the Envoy network filter.
pub struct EnvoyNetworkFilterImpl {
  pub(crate) raw: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
}

impl EnvoyNetworkFilterImpl {
  pub fn new(raw: abi::envoy_dynamic_module_type_network_filter_envoy_ptr) -> Self {
    Self { raw }
  }
}

impl EnvoyNetworkFilter for EnvoyNetworkFilterImpl {
  fn get_read_buffer_chunks(&mut self) -> (Vec<EnvoyBuffer<'_>>, usize) {
    let raw = self.raw;
    let count =
      unsafe { abi::envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks_size(raw) };
    read_buffer_chunks(count, |chunks| unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_read_buffer_chunks(raw, chunks)
    })
  }

  fn get_write_buffer_chunks(&mut self) -> (Vec<EnvoyBuffer<'_>>, usize) {
    let raw = self.raw;
    let count = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks_size(raw)
    };
    read_buffer_chunks(count, |chunks| unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_write_buffer_chunks(raw, chunks)
    })
  }

  fn drain_read_buffer(&mut self, length: usize) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_drain_read_buffer(self.raw, length);
    }
  }

  fn drain_write_buffer(&mut self, length: usize) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_drain_write_buffer(self.raw, length);
    }
  }

  fn take_read_buffer_front_slice(&mut self) -> Option<EnvoyBufferSlice> {
    let mut raw = std::ptr::null_mut();
    let mut data = abi::envoy_dynamic_module_type_network_filter_buffer_slice_data {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let taken = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_take_read_buffer_front_slice(
        self.raw, &mut raw, &mut data,
      )
    };
    if !taken {
      return None;
    }
    // SAFETY: The take returned true, so `raw` is a slice nothing has deleted and `data` its bytes.
    unsafe { EnvoyBufferSlice::from_raw(raw, data) }
  }

  fn take_write_buffer_front_slice(&mut self) -> Option<EnvoyBufferSlice> {
    let mut raw = std::ptr::null_mut();
    let mut data = abi::envoy_dynamic_module_type_network_filter_buffer_slice_data {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let taken = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_take_write_buffer_front_slice(
        self.raw, &mut raw, &mut data,
      )
    };
    if !taken {
      return None;
    }
    // SAFETY: The take returned true, so `raw` is a slice nothing has deleted and `data` its bytes.
    unsafe { EnvoyBufferSlice::from_raw(raw, data) }
  }

  fn prepend_read_buffer(&mut self, data: &[u8]) {
    unsafe {
      let buffer = abi::envoy_dynamic_module_type_module_buffer {
        ptr: data.as_ptr() as abi::envoy_dynamic_module_type_buffer_module_ptr,
        length: data.len(),
      };
      abi::envoy_dynamic_module_callback_network_filter_prepend_read_buffer(self.raw, buffer);
    }
  }

  fn append_read_buffer(&mut self, data: &[u8]) {
    unsafe {
      let buffer = abi::envoy_dynamic_module_type_module_buffer {
        ptr: data.as_ptr() as abi::envoy_dynamic_module_type_buffer_module_ptr,
        length: data.len(),
      };
      abi::envoy_dynamic_module_callback_network_filter_append_read_buffer(self.raw, buffer);
    }
  }

  fn prepend_write_buffer(&mut self, data: &[u8]) {
    unsafe {
      let buffer = abi::envoy_dynamic_module_type_module_buffer {
        ptr: data.as_ptr() as abi::envoy_dynamic_module_type_buffer_module_ptr,
        length: data.len(),
      };
      abi::envoy_dynamic_module_callback_network_filter_prepend_write_buffer(self.raw, buffer);
    }
  }

  fn append_write_buffer(&mut self, data: &[u8]) {
    unsafe {
      let buffer = abi::envoy_dynamic_module_type_module_buffer {
        ptr: data.as_ptr() as abi::envoy_dynamic_module_type_buffer_module_ptr,
        length: data.len(),
      };
      abi::envoy_dynamic_module_callback_network_filter_append_write_buffer(self.raw, buffer);
    }
  }

  fn write(&mut self, data: &[u8], end_stream: bool) {
    unsafe {
      let buffer = abi::envoy_dynamic_module_type_module_buffer {
        ptr: data.as_ptr() as abi::envoy_dynamic_module_type_buffer_module_ptr,
        length: data.len(),
      };
      abi::envoy_dynamic_module_callback_network_filter_write(self.raw, buffer, end_stream);
    }
  }

  fn inject_read_data(&mut self, data: &[u8], end_stream: bool) {
    unsafe {
      let buffer = abi::envoy_dynamic_module_type_module_buffer {
        ptr: data.as_ptr() as abi::envoy_dynamic_module_type_buffer_module_ptr,
        length: data.len(),
      };
      abi::envoy_dynamic_module_callback_network_filter_inject_read_data(
        self.raw, buffer, end_stream,
      );
    }
  }

  fn inject_write_data(&mut self, data: &[u8], end_stream: bool) {
    unsafe {
      let buffer = abi::envoy_dynamic_module_type_module_buffer {
        ptr: data.as_ptr() as abi::envoy_dynamic_module_type_buffer_module_ptr,
        length: data.len(),
      };
      abi::envoy_dynamic_module_callback_network_filter_inject_write_data(
        self.raw, buffer, end_stream,
      );
    }
  }

  fn inject_read_buffer_slice(
    &mut self,
    slice: EnvoyBufferSlice,
    range: std::ops::Range<usize>,
    end_stream: bool,
  ) -> Result<(), EnvoyBufferSlice> {
    let filter = self.raw;
    slice.hand_back(
      range,
      |raw, offset, length| unsafe {
        abi::envoy_dynamic_module_callback_network_filter_inject_read_buffer_slice(
          filter, raw, offset, length, end_stream,
        )
      },
      |bytes| self.inject_read_data(bytes, end_stream),
    )
  }

  fn inject_write_buffer_slice(
    &mut self,
    slice: EnvoyBufferSlice,
    range: std::ops::Range<usize>,
    end_stream: bool,
  ) -> Result<(), EnvoyBufferSlice> {
    let filter = self.raw;
    slice.hand_back(
      range,
      |raw, offset, length| unsafe {
        abi::envoy_dynamic_module_callback_network_filter_inject_write_buffer_slice(
          filter, raw, offset, length, end_stream,
        )
      },
      |bytes| self.inject_write_data(bytes, end_stream),
    )
  }

  fn continue_reading(&mut self) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_continue_reading(self.raw);
    }
  }

  fn close(&mut self, close_type: abi::envoy_dynamic_module_type_network_connection_close_type) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_close(self.raw, close_type);
    }
  }

  fn get_connection_id(&self) -> u64 {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_get_connection_id(self.raw) }
  }

  fn get_remote_address(&self) -> (String, u32) {
    let mut address = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let mut port: u32 = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_remote_address(
        self.raw,
        &mut address as *mut _ as *mut _,
        &mut port,
      )
    };
    if !result || address.length == 0 || address.ptr.is_null() {
      return (String::new(), 0);
    }
    let address =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(address.ptr as *const u8, address.length) };
    (address.into_owned(), port)
  }

  fn get_local_address(&self) -> (String, u32) {
    let mut address = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let mut port: u32 = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_local_address(
        self.raw,
        &mut address as *mut _ as *mut _,
        &mut port,
      )
    };
    if !result || address.length == 0 || address.ptr.is_null() {
      return (String::new(), 0);
    }
    let address =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(address.ptr as *const u8, address.length) };
    (address.into_owned(), port)
  }

  fn is_ssl(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_is_ssl(self.raw) }
  }

  fn disable_close(&mut self, disabled: bool) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_disable_close(self.raw, disabled);
    }
  }

  fn close_with_details(
    &mut self,
    close_type: abi::envoy_dynamic_module_type_network_connection_close_type,
    details: &str,
  ) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_close_with_details(
        self.raw,
        close_type,
        str_to_module_buffer(details),
      );
    }
  }

  fn get_requested_server_name(&self) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_requested_server_name(
        self.raw,
        &mut result as *mut _ as *mut _,
      )
    };
    if success && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const _, result.length) })
    } else {
      None
    }
  }

  fn get_attribute_string(
    &self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_attribute_string(
        self.raw,
        attribute_id,
        &mut result as *mut _ as *mut _,
      )
    };
    if success {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const _, result.length) })
    } else {
      None
    }
  }

  fn get_attribute_int(
    &self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<i64> {
    let mut result: i64 = 0;
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_attribute_int(
        self.raw,
        attribute_id,
        &mut result as *mut _ as *mut _,
      )
    };
    if success {
      Some(result)
    } else {
      None
    }
  }

  fn get_attribute_bool(
    &self,
    attribute_id: abi::envoy_dynamic_module_type_attribute_id,
  ) -> Option<bool> {
    let mut result: bool = false;
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_attribute_bool(
        self.raw,
        attribute_id,
        &mut result as *mut _ as *mut _,
      )
    };
    if success {
      Some(result)
    } else {
      None
    }
  }

  fn get_direct_remote_address(&self) -> Option<(EnvoyBuffer<'_>, u32)> {
    let mut address = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let mut port: u32 = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_direct_remote_address(
        self.raw,
        &mut address as *mut _ as *mut _,
        &mut port,
      )
    };
    if !result || address.length == 0 || address.ptr.is_null() {
      return None;
    }
    Some((
      unsafe { EnvoyBuffer::new_from_raw(address.ptr as *const _, address.length) },
      port,
    ))
  }

  fn get_ssl_uri_sans(&self) -> Vec<EnvoyBuffer<'_>> {
    let size =
      unsafe { abi::envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans_size(self.raw) };
    if size == 0 {
      return Vec::new();
    }

    let mut sans_buffers: Vec<EnvoyBuffer> = Vec::with_capacity(size);
    let ok = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_ssl_uri_sans(
        self.raw,
        sans_buffers.as_mut_ptr() as *mut abi::envoy_dynamic_module_type_envoy_buffer,
      )
    };
    if !ok {
      return Vec::new();
    }
    unsafe {
      sans_buffers.set_len(size);
    }
    sans_buffers
  }

  fn get_ssl_dns_sans(&self) -> Vec<EnvoyBuffer<'_>> {
    let size =
      unsafe { abi::envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans_size(self.raw) };
    if size == 0 {
      return Vec::new();
    }

    let mut sans_buffers: Vec<EnvoyBuffer> = Vec::with_capacity(size);
    let ok = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_ssl_dns_sans(
        self.raw,
        sans_buffers.as_mut_ptr() as *mut abi::envoy_dynamic_module_type_envoy_buffer,
      )
    };
    if !ok {
      return Vec::new();
    }
    unsafe {
      sans_buffers.set_len(size);
    }
    sans_buffers
  }

  fn get_ssl_subject(&self) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_ssl_subject(
        self.raw,
        &mut result as *mut _ as *mut _,
      )
    };
    if success && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const _, result.length) })
    } else {
      None
    }
  }

  fn set_filter_state_bytes(&mut self, key: &[u8], value: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_filter_state_bytes(
        self.raw,
        bytes_to_module_buffer(key),
        abi::envoy_dynamic_module_type_module_buffer {
          ptr: value.as_ptr() as abi::envoy_dynamic_module_type_buffer_module_ptr,
          length: value.len(),
        },
      )
    }
  }

  fn get_filter_state_bytes(&self, key: &[u8]) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_get_filter_state_bytes(
        self.raw,
        bytes_to_module_buffer(key),
        &mut result as *mut _ as *mut _,
      )
    };
    if success && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const _, result.length) })
    } else {
      None
    }
  }

  fn set_filter_state_typed(&mut self, key: &[u8], value: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_filter_state_typed(
        self.raw,
        bytes_to_module_buffer(key),
        bytes_to_module_buffer(value),
      )
    }
  }

  fn get_filter_state_typed(&self, key: &[u8]) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_get_filter_state_typed(
        self.raw,
        bytes_to_module_buffer(key),
        &mut result as *mut _ as *mut _,
      )
    };
    if success && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const _, result.length) })
    } else {
      None
    }
  }

  fn set_dynamic_metadata_string(&mut self, namespace: &str, key: &str, value: &str) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_dynamic_metadata_string(
        self.raw,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        str_to_module_buffer(value),
      )
    }
  }

  fn set_dynamic_metadata_bytes(&mut self, namespace: &str, key: &str, value: &[u8]) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_dynamic_metadata_string(
        self.raw,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        bytes_to_module_buffer(value),
      )
    }
  }

  fn set_dynamic_metadata_string_batch(&mut self, namespace: &str, entries: &[(&str, &str)]) {
    type KvPair<'a> = (&'a str, &'a str);

    debug_assert!({
      let pair: KvPair<'_> = ("test", "value");
      let constructed = abi::envoy_dynamic_module_type_module_key_value_pair {
        key_ptr: pair.0.as_ptr() as *const _,
        key_length: pair.0.len(),
        value_ptr: pair.1.as_ptr() as *const _,
        value_length: pair.1.len(),
      };
      let punned = unsafe {
        std::mem::transmute::<KvPair, abi::envoy_dynamic_module_type_module_key_value_pair>(pair)
      };
      constructed == punned
    });

    unsafe {
      abi::envoy_dynamic_module_callback_network_set_dynamic_metadata_string_batch(
        self.raw,
        str_to_module_buffer(namespace),
        entries.as_ptr() as *const abi::envoy_dynamic_module_type_module_key_value_pair,
        entries.len(),
      )
    }
  }

  fn set_dynamic_metadata_struct(&mut self, namespace: &str, serialized_struct: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_dynamic_metadata_struct(
        self.raw,
        str_to_module_buffer(namespace),
        bytes_to_module_buffer(serialized_struct),
      )
    }
  }

  fn set_dynamic_typed_metadata(&mut self, namespace: &str, serialized_any: &[u8]) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_dynamic_typed_metadata(
        self.raw,
        str_to_module_buffer(namespace),
        bytes_to_module_buffer(serialized_any),
      )
    }
  }

  fn get_dynamic_metadata_string(&self, namespace: &str, key: &str) -> Option<EnvoyBuffer<'_>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_get_dynamic_metadata_string(
        self.raw,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        &mut result as *mut _ as *mut _,
      )
    };
    if success && !result.ptr.is_null() && result.length > 0 {
      Some(unsafe { EnvoyBuffer::new_from_raw(result.ptr as *const u8, result.length) })
    } else {
      None
    }
  }

  fn set_dynamic_metadata_number(&mut self, namespace: &str, key: &str, value: f64) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_dynamic_metadata_number(
        self.raw,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        value,
      )
    }
  }

  fn get_dynamic_metadata_number(&self, namespace: &str, key: &str) -> Option<f64> {
    let mut result: f64 = 0.0;
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_get_dynamic_metadata_number(
        self.raw,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        &mut result,
      )
    };
    if success {
      Some(result)
    } else {
      None
    }
  }

  fn set_dynamic_metadata_bool(&mut self, namespace: &str, key: &str, value: bool) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_dynamic_metadata_bool(
        self.raw,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        value,
      )
    }
  }

  fn get_dynamic_metadata_bool(&self, namespace: &str, key: &str) -> Option<bool> {
    let mut result: bool = false;
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_get_dynamic_metadata_bool(
        self.raw,
        str_to_module_buffer(namespace),
        str_to_module_buffer(key),
        &mut result,
      )
    };
    if success {
      Some(result)
    } else {
      None
    }
  }

  fn set_socket_option_int(
    &mut self,
    level: i64,
    name: i64,
    state: abi::envoy_dynamic_module_type_socket_option_state,
    value: i64,
  ) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_socket_option_int(
        self.raw, level, name, state, value,
      )
    }
  }

  fn set_socket_option_bytes(
    &mut self,
    level: i64,
    name: i64,
    state: abi::envoy_dynamic_module_type_socket_option_state,
    value: &[u8],
  ) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_set_socket_option_bytes(
        self.raw,
        level,
        name,
        state,
        abi::envoy_dynamic_module_type_module_buffer {
          ptr: value.as_ptr() as *const _,
          length: value.len(),
        },
      )
    }
  }

  fn get_socket_option_int(
    &self,
    level: i64,
    name: i64,
    state: abi::envoy_dynamic_module_type_socket_option_state,
  ) -> Option<i64> {
    let mut value: i64 = 0;
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_get_socket_option_int(
        self.raw, level, name, state, &mut value,
      )
    };
    if success {
      Some(value)
    } else {
      None
    }
  }

  fn get_socket_option_bytes(
    &self,
    level: i64,
    name: i64,
    state: abi::envoy_dynamic_module_type_socket_option_state,
  ) -> Option<Vec<u8>> {
    let mut result = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_get_socket_option_bytes(
        self.raw,
        level,
        name,
        state,
        &mut result as *mut _ as *mut _,
      )
    };
    if success && !result.ptr.is_null() && result.length > 0 {
      let slice = unsafe {
        crate::ffi_helpers::slice_from_raw_or_empty(result.ptr as *const u8, result.length)
      };
      Some(slice.to_vec())
    } else {
      None
    }
  }

  fn get_socket_options(&self) -> Vec<SocketOption> {
    let size =
      unsafe { abi::envoy_dynamic_module_callback_network_get_socket_options_size(self.raw) };
    if size == 0 {
      return Vec::new();
    }
    let mut options: Vec<abi::envoy_dynamic_module_type_socket_option> = vec![
      abi::envoy_dynamic_module_type_socket_option {
        level: 0,
        name: 0,
        state: abi::envoy_dynamic_module_type_socket_option_state::Prebind,
        value_type: abi::envoy_dynamic_module_type_socket_option_value_type::Int,
        int_value: 0,
        byte_value: abi::envoy_dynamic_module_type_envoy_buffer {
          ptr: std::ptr::null(),
          length: 0,
        },
      };
      size
    ];
    unsafe {
      abi::envoy_dynamic_module_callback_network_get_socket_options(self.raw, options.as_mut_ptr())
    };

    options
      .into_iter()
      .map(|opt| {
        let value = match opt.value_type {
          abi::envoy_dynamic_module_type_socket_option_value_type::Int => {
            SocketOptionValue::Int(opt.int_value)
          },
          abi::envoy_dynamic_module_type_socket_option_value_type::Bytes => {
            if !opt.byte_value.ptr.is_null() && opt.byte_value.length > 0 {
              let bytes = unsafe {
                crate::ffi_helpers::slice_from_raw_or_empty(
                  opt.byte_value.ptr as *const u8,
                  opt.byte_value.length,
                )
                .to_vec()
              };
              SocketOptionValue::Bytes(bytes)
            } else {
              SocketOptionValue::Bytes(Vec::new())
            }
          },
        };
        SocketOption {
          level: opt.level,
          name: opt.name,
          state: opt.state,
          value,
        }
      })
      .collect()
  }

  fn send_http_callout<'a>(
    &mut self,
    cluster_name: &'a str,
    headers: Vec<(&'a str, &'a [u8])>,
    body: Option<&'a [u8]>,
    timeout_milliseconds: u64,
  ) -> (abi::envoy_dynamic_module_type_http_callout_init_result, u64) {
    let mut callout_id: u64 = 0;

    // Convert headers to module HTTP headers.
    let module_headers: Vec<abi::envoy_dynamic_module_type_module_http_header> = headers
      .iter()
      .map(|(k, v)| abi::envoy_dynamic_module_type_module_http_header {
        key_ptr: k.as_ptr() as *const _,
        key_length: k.len(),
        value_ptr: v.as_ptr() as *const _,
        value_length: v.len(),
      })
      .collect();

    let body_buffer = match body {
      Some(b) => abi::envoy_dynamic_module_type_module_buffer {
        ptr: b.as_ptr() as *const _,
        length: b.len(),
      },
      None => abi::envoy_dynamic_module_type_module_buffer {
        ptr: std::ptr::null(),
        length: 0,
      },
    };

    let result = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_http_callout(
        self.raw,
        &mut callout_id,
        str_to_module_buffer(cluster_name),
        module_headers.as_ptr() as *mut _,
        module_headers.len(),
        body_buffer,
        timeout_milliseconds,
      )
    };

    (result, callout_id)
  }

  fn increment_counter(
    &self,
    id: EnvoyCounterId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyCounterId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_increment_counter(self.raw, id, value)
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn set_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res =
      unsafe { abi::envoy_dynamic_module_callback_network_filter_set_gauge(self.raw, id, value) };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn increase_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_increment_gauge(self.raw, id, value)
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn decrease_gauge(
    &self,
    id: EnvoyGaugeId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyGaugeId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_decrement_gauge(self.raw, id, value)
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn record_histogram_value(
    &self,
    id: EnvoyHistogramId,
    value: u64,
  ) -> Result<(), envoy_dynamic_module_type_metrics_result> {
    let EnvoyHistogramId(id) = id;
    let res = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_record_histogram_value(self.raw, id, value)
    };
    if res == envoy_dynamic_module_type_metrics_result::Success {
      Ok(())
    } else {
      Err(res)
    }
  }

  fn get_cluster_host_count(&self, cluster_name: &str, priority: u32) -> Option<ClusterHostCount> {
    let mut total: usize = 0;
    let mut healthy: usize = 0;
    let mut degraded: usize = 0;
    let success = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_cluster_host_count(
        self.raw,
        str_to_module_buffer(cluster_name),
        priority,
        &mut total as *mut _,
        &mut healthy as *mut _,
        &mut degraded as *mut _,
      )
    };
    if success {
      Some(ClusterHostCount {
        total,
        healthy,
        degraded,
      })
    } else {
      None
    }
  }

  fn get_upstream_host_address(&self) -> Option<(EnvoyBuffer<'_>, u32)> {
    let mut address = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let mut port: u32 = 0;
    let result = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_upstream_host_address(
        self.raw,
        &mut address as *mut _ as *mut _,
        &mut port,
      )
    };
    if !result || address.length == 0 || address.ptr.is_null() {
      return None;
    }
    Some((
      unsafe { EnvoyBuffer::new_from_raw(address.ptr as *const u8, address.length) },
      port,
    ))
  }

  fn get_upstream_host_hostname(&self) -> Option<EnvoyBuffer<'_>> {
    let mut hostname = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let result = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_upstream_host_hostname(
        self.raw,
        &mut hostname as *mut _ as *mut _,
      )
    };
    if !result || hostname.length == 0 || hostname.ptr.is_null() {
      return None;
    }
    Some(unsafe { EnvoyBuffer::new_from_raw(hostname.ptr as *const u8, hostname.length) })
  }

  fn get_upstream_host_cluster(&self) -> Option<EnvoyBuffer<'_>> {
    let mut cluster_name = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null_mut(),
      length: 0,
    };
    let result = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_upstream_host_cluster(
        self.raw,
        &mut cluster_name as *mut _ as *mut _,
      )
    };
    if !result || cluster_name.length == 0 || cluster_name.ptr.is_null() {
      return None;
    }
    Some(unsafe { EnvoyBuffer::new_from_raw(cluster_name.ptr as *const u8, cluster_name.length) })
  }

  fn has_upstream_host(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_has_upstream_host(self.raw) }
  }

  fn get_upstream_connection_id(&self) -> Option<NonZero<u64>> {
    NonZero::new(unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_upstream_connection_id(self.raw)
    })
  }

  fn set_upstream_host(&mut self, cluster_name: &str, address: &str, port: u32) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_set_upstream_host(
        self.raw,
        str_to_module_buffer(cluster_name),
        str_to_module_buffer(address),
        port,
      )
    }
  }

  fn set_upstream_cluster(&mut self, cluster_name: &str) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_set_upstream_cluster(
        self.raw,
        str_to_module_buffer(cluster_name),
      )
    }
  }

  fn set_upstream_local_address(&mut self, address: &str, port: u32) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_set_upstream_local_address(
        self.raw,
        str_to_module_buffer(address),
        port,
      )
    }
  }

  fn set_upstream_transport_failure_reason(&mut self, reason: &str) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_set_upstream_transport_failure_reason(
        self.raw,
        str_to_module_buffer(reason),
      )
    }
  }

  fn set_upstream_local_close_reason(&mut self, reason: &str) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_set_upstream_local_close_reason(
        self.raw,
        str_to_module_buffer(reason),
      )
    }
  }

  fn set_upstream_detected_close_type(
    &mut self,
    close_type: abi::envoy_dynamic_module_type_detected_close_type,
  ) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_set_upstream_detected_close_type(
        self.raw, close_type,
      )
    }
  }

  fn set_upstream_request_attempt_count(&mut self, attempt_count: u32) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_set_upstream_request_attempt_count(
        self.raw,
        attempt_count,
      )
    }
  }

  fn record_upstream_timing(
    &mut self,
    event: abi::envoy_dynamic_module_type_upstream_timing_event,
  ) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_record_upstream_timing(self.raw, event)
    }
  }

  fn add_upstream_wire_bytes(&mut self, bytes_received: u64, bytes_sent: u64) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_add_upstream_wire_bytes(
        self.raw,
        bytes_received,
        bytes_sent,
      )
    }
  }

  fn add_downstream_wire_bytes(&mut self, bytes_received: u64, bytes_sent: u64) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_add_downstream_wire_bytes(
        self.raw,
        bytes_received,
        bytes_sent,
      )
    }
  }

  fn set_response_flag(&mut self, flag: abi::envoy_dynamic_module_type_response_flag) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_set_response_flag(self.raw, flag) }
  }

  fn add_custom_flag(&mut self, flag: &str) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_add_custom_flag(
        self.raw,
        str_to_module_buffer(flag),
      )
    }
  }

  fn flush_access_log(
    &mut self,
    access_log_type: abi::envoy_dynamic_module_type_access_log_type,
  ) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_flush_access_log(self.raw, access_log_type)
    }
  }

  fn start_downstream_secure_transport(&mut self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_start_downstream_secure_transport(self.raw)
    }
  }

  fn start_upstream_secure_transport(&mut self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_start_upstream_secure_transport(self.raw)
    }
  }

  fn get_connection_state(&self) -> abi::envoy_dynamic_module_type_network_connection_state {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_get_connection_state(self.raw) }
  }

  fn read_disable(
    &mut self,
    disable: bool,
  ) -> abi::envoy_dynamic_module_type_network_read_disable_status {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_read_disable(self.raw, disable) }
  }

  fn read_enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_read_enabled(self.raw) }
  }

  fn is_half_close_enabled(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_is_half_close_enabled(self.raw) }
  }

  fn enable_half_close(&mut self, enabled: bool) {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_enable_half_close(self.raw, enabled)
    }
  }

  fn get_buffer_limit(&self) -> u32 {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_get_buffer_limit(self.raw) }
  }

  fn set_buffer_limits(&mut self, limit: u32) {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_set_buffer_limits(self.raw, limit) }
  }

  fn above_high_watermark(&self) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_above_high_watermark(self.raw) }
  }
  fn get_connection_write_buffer_length(&self) -> Option<u64> {
    let mut length: u64 = 0;
    let reported = unsafe {
      abi::envoy_dynamic_module_callback_network_filter_get_connection_write_buffer_length(
        self.raw,
        &mut length,
      )
    };
    reported.then_some(length)
  }
  fn enable_write_buffer_drained_events(&mut self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_network_filter_enable_write_buffer_drained_events(self.raw)
    }
  }

  fn new_scheduler(&self) -> impl EnvoyNetworkFilterScheduler + 'static {
    unsafe {
      let scheduler_ptr = abi::envoy_dynamic_module_callback_network_filter_scheduler_new(self.raw);
      EnvoyNetworkFilterSchedulerImpl {
        raw_ptr: scheduler_ptr,
      }
    }
  }

  fn get_worker_index(&self) -> u32 {
    unsafe { abi::envoy_dynamic_module_callback_network_filter_get_worker_index(self.raw) }
  }

  fn new_timer(&self) -> Option<Box<dyn EnvoyNetworkFilterTimer>> {
    let raw_ptr = unsafe { abi::envoy_dynamic_module_callback_network_filter_timer_new(self.raw) };
    if raw_ptr.is_null() {
      return None;
    }
    Some(Box::new(EnvoyNetworkFilterTimerImpl { raw_ptr }))
  }
}

// Network Filter Event Hook Implementations

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_config_new(
    envoy_filter_config_ptr: abi::envoy_dynamic_module_type_network_filter_config_envoy_ptr,
    name: abi::envoy_dynamic_module_type_envoy_buffer,
    config: abi::envoy_dynamic_module_type_envoy_buffer,
  ) -> abi::envoy_dynamic_module_type_network_filter_config_module_ptr {
    let mut envoy_filter_config = EnvoyNetworkFilterConfigImpl::new(envoy_filter_config_ptr);
    let name_str =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(name.ptr as *const u8, name.length) };
    let config_slice = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(config.ptr as *const u8, config.length)
    };
    init_network_filter_config(
      &mut envoy_filter_config,
      name_str.as_ref(),
      config_slice,
      NEW_NETWORK_FILTER_CONFIG_FUNCTION
        .get()
        .expect("NEW_NETWORK_FILTER_CONFIG_FUNCTION must be set"),
    )
  }
  on_panic = std::ptr::null()
}

pub(crate) fn init_network_filter_config<EC: EnvoyNetworkFilterConfig, ENF: EnvoyNetworkFilter>(
  envoy_filter_config: &mut EC,
  name: &str,
  config: &[u8],
  new_network_filter_config_fn: &NewNetworkFilterConfigFunction<EC, ENF>,
) -> abi::envoy_dynamic_module_type_network_filter_config_module_ptr {
  let network_filter_config = new_network_filter_config_fn(envoy_filter_config, name, config);
  match network_filter_config {
    Some(config) => wrap_into_c_void_ptr!(config),
    None => std::ptr::null(),
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_network_filter_config_destroy(
    filter_config_ptr: abi::envoy_dynamic_module_type_network_filter_config_module_ptr,
  ) {
    drop_wrapped_c_void_ptr!(
      filter_config_ptr,
      NetworkFilterConfig<EnvoyNetworkFilterImpl>
    );
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_network_filter_new(
    filter_config_ptr: abi::envoy_dynamic_module_type_network_filter_config_module_ptr,
    envoy_filter_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
  ) -> abi::envoy_dynamic_module_type_network_filter_module_ptr {
    let mut envoy_filter = EnvoyNetworkFilterImpl::new(envoy_filter_ptr);
    let filter_config = {
      let raw = filter_config_ptr as *const *const dyn NetworkFilterConfig<EnvoyNetworkFilterImpl>;
      &**raw
    };
    envoy_dynamic_module_on_network_filter_new_impl(&mut envoy_filter, filter_config)
  }
  on_panic = std::ptr::null()
}

pub(crate) fn envoy_dynamic_module_on_network_filter_new_impl(
  envoy_filter: &mut EnvoyNetworkFilterImpl,
  filter_config: &dyn NetworkFilterConfig<EnvoyNetworkFilterImpl>,
) -> abi::envoy_dynamic_module_type_network_filter_module_ptr {
  let filter = filter_config.new_network_filter(envoy_filter);
  wrap_into_c_void_ptr!(filter)
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_new_connection(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    filter.on_new_connection(&mut EnvoyNetworkFilterImpl::new(envoy_ptr))
  }
  on_panic = abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_read(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
    data_length: usize,
    end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    filter.on_read(
      &mut EnvoyNetworkFilterImpl::new(envoy_ptr),
      data_length,
      end_stream,
    )
  }
  on_panic = abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_write(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
    data_length: usize,
    end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_on_network_filter_data_status {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    filter.on_write(
      &mut EnvoyNetworkFilterImpl::new(envoy_ptr),
      data_length,
      end_stream,
    )
  }
  on_panic = abi::envoy_dynamic_module_type_on_network_filter_data_status::StopIteration
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_event(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
    event: abi::envoy_dynamic_module_type_network_connection_event,
  ) {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    filter.on_event(&mut EnvoyNetworkFilterImpl::new(envoy_ptr), event);
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_destroy(
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
  ) {
    let _ =
      unsafe { Box::from_raw(filter_ptr as *mut Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>) };
  }
}

ffi_export! {
  /// # Safety
  /// Caller must ensure `filter_ptr`, `headers`, and `body_chunks` point to valid memory for the
  /// provided sizes, and that the pointed-to data lives for the duration of this call.
  unsafe fn envoy_dynamic_module_on_network_filter_http_callout_done(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
    callout_id: u64,
    result: abi::envoy_dynamic_module_type_http_callout_result,
    headers: *const abi::envoy_dynamic_module_type_envoy_http_header,
    headers_size: usize,
    body_chunks: *const abi::envoy_dynamic_module_type_envoy_buffer,
    body_chunks_size: usize,
  ) {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };

    // Convert headers to Vec<(EnvoyBuffer, EnvoyBuffer)>.
    let headers_slice =
      unsafe { crate::ffi_helpers::slice_from_raw_or_empty(headers, headers_size) };
    let header_vec: Vec<(EnvoyBuffer, EnvoyBuffer)> = headers_slice
      .iter()
      .map(|h| {
        (
          unsafe { EnvoyBuffer::new_from_raw(h.key_ptr as *const _, h.key_length) },
          unsafe { EnvoyBuffer::new_from_raw(h.value_ptr as *const _, h.value_length) },
        )
      })
      .collect();

    // Convert body chunks to Vec<EnvoyBuffer>.
    let chunks_slice =
      unsafe { crate::ffi_helpers::slice_from_raw_or_empty(body_chunks, body_chunks_size) };
    let body_vec: Vec<EnvoyBuffer> = chunks_slice
      .iter()
      .map(|c| unsafe { EnvoyBuffer::new_from_raw(c.ptr as *const _, c.length) })
      .collect();

    filter.on_http_callout_done(
      &mut EnvoyNetworkFilterImpl::new(envoy_ptr),
      callout_id,
      result,
      header_vec,
      body_vec,
    );
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_scheduled(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
    event_id: u64,
  ) {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    filter.on_scheduled(&mut EnvoyNetworkFilterImpl::new(envoy_ptr), event_id);
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_config_scheduled(
    filter_config_ptr: abi::envoy_dynamic_module_type_network_filter_config_module_ptr,
    event_id: u64,
  ) {
    let filter_config = {
      let raw = filter_config_ptr as *const *const dyn NetworkFilterConfig<EnvoyNetworkFilterImpl>;
      unsafe { &**raw }
    };
    filter_config.on_config_scheduled(event_id);
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_config_timer_fired(
    filter_config_envoy_ptr: abi::envoy_dynamic_module_type_network_filter_config_envoy_ptr,
    filter_config_module_ptr: abi::envoy_dynamic_module_type_network_filter_config_module_ptr,
    timer_ptr: abi::envoy_dynamic_module_type_network_filter_config_timer_module_ptr,
  ) {
    let filter_config = {
      let raw =
        filter_config_module_ptr as *const *const dyn NetworkFilterConfig<EnvoyNetworkFilterImpl>;
      unsafe { &**raw }
    };
    // Non-owning reference so the config can re-arm the timer it already owns.
    let timer_ref = EnvoyNetworkFilterConfigTimerRef { raw_ptr: timer_ptr };
    filter_config.on_config_timer_fired(
      &mut EnvoyNetworkFilterConfigImpl::new(filter_config_envoy_ptr),
      &timer_ref,
    );
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_above_write_buffer_high_watermark(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
  ) {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    filter.on_above_write_buffer_high_watermark(&mut EnvoyNetworkFilterImpl::new(envoy_ptr));
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_below_write_buffer_low_watermark(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
  ) {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    filter.on_below_write_buffer_low_watermark(&mut EnvoyNetworkFilterImpl::new(envoy_ptr));
  }
}
ffi_export! {
  fn envoy_dynamic_module_on_network_filter_timer_fired(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
    timer_ptr: abi::envoy_dynamic_module_type_network_filter_timer_module_ptr,
  ) {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    // Non-owning reference so the module can re-arm the timer it already owns.
    let timer_ref = EnvoyNetworkFilterTimerRef { raw_ptr: timer_ptr };
    filter.on_timer_fired(&mut EnvoyNetworkFilterImpl::new(envoy_ptr), &timer_ref);
  }
}

ffi_export! {
  fn envoy_dynamic_module_on_network_filter_write_buffer_drained(
    envoy_ptr: abi::envoy_dynamic_module_type_network_filter_envoy_ptr,
    filter_ptr: abi::envoy_dynamic_module_type_network_filter_module_ptr,
  ) {
    // The hooks only ever take a shared reference to the filter, since Envoy can re-enter a hook
    // of the same filter from inside another one.
    let filter = filter_ptr as *const Box<dyn NetworkFilter<EnvoyNetworkFilterImpl>>;
    let filter = unsafe { &*filter };
    filter.on_write_buffer_drained(&mut EnvoyNetworkFilterImpl::new(envoy_ptr));
  }
}
