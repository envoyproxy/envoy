//! Transport socket support for dynamic modules.
//!
//! This module provides traits and types for implementing custom transport sockets as dynamic
//! modules. A transport socket performs I/O and participates in connection lifecycle for TCP
//! connections in Envoy.

use crate::{
  abi,
  bytes_to_module_buffer,
  drop_wrapped_c_void_ptr,
  ffi_export,
  wrap_into_c_void_ptr,
};
#[cfg(any(test, feature = "mock"))]
use mockall::*;
use std::cell::RefCell;

thread_local! {
  // Scratch for the ABI write slice descriptors read by `copy_write_buffer`. Reused across writes on
  // the same worker thread to avoid a per-call allocation. It is only borrowed within a single call.
  static WRITE_SLICE_SCRATCH: RefCell<Vec<abi::envoy_dynamic_module_type_envoy_buffer>> =
    const { RefCell::new(Vec::new()) };
}

// Copies the write buffer slices into `out`. The `get_slices` closure wraps the ABI slice getter so
// this logic stays unit-testable. It is called first with a null buffer to learn the slice count
// and then with the scratch buffer to fill it. The descriptor scratch is reused across calls and
// the output is pre-sized from the summed slice lengths so a large write does not repeatedly
// reallocate.
fn copy_write_buffer_slices(
  out: &mut Vec<u8>,
  get_slices: impl Fn(*mut abi::envoy_dynamic_module_type_envoy_buffer, *mut usize),
) {
  let mut count: usize = 0;
  get_slices(std::ptr::null_mut(), &mut count);
  if count == 0 {
    return;
  }
  WRITE_SLICE_SCRATCH.with(|scratch| {
    let mut slices = scratch.borrow_mut();
    slices.clear();
    slices.resize(
      count,
      abi::envoy_dynamic_module_type_envoy_buffer {
        ptr: std::ptr::null(),
        length: 0,
      },
    );
    let mut filled = count;
    get_slices(slices.as_mut_ptr(), &mut filled);
    let filled = filled.min(count);
    let total: usize = slices[.. filled].iter().map(|slice| slice.length).sum();
    out.reserve(total);
    for slice in &slices[.. filled] {
      if slice.ptr.is_null() || slice.length == 0 {
        continue;
      }
      let bytes = unsafe { std::slice::from_raw_parts(slice.ptr as *const u8, slice.length) };
      out.extend_from_slice(bytes);
    }
  });
}

/// What should happen to the connection after a transport socket read or write completes.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PostIoAction {
  KeepOpen,
  Close,
  /// Closes the connection as reset by the peer.
  Reset,
}

/// Result of a transport socket read or write operation.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct IoResult {
  /// Whether the connection should stay open or close after this I/O.
  pub action: PostIoAction,
  /// Number of bytes consumed from the relevant buffer or written to the transport.
  pub bytes_processed: usize,
  /// True when the read side observed end-of-stream.
  pub end_stream_read: bool,
}

impl IoResult {
  /// Builds a result that keeps the connection open.
  pub fn keep_open(bytes_processed: usize, end_stream_read: bool) -> Self {
    Self {
      action: PostIoAction::KeepOpen,
      bytes_processed,
      end_stream_read,
    }
  }

  /// Builds a result that closes the connection after this I/O.
  pub fn close(bytes_processed: usize, end_stream_read: bool) -> Self {
    Self {
      action: PostIoAction::Close,
      bytes_processed,
      end_stream_read,
    }
  }

  /// Builds a result that closes the connection as reset by the peer.
  pub fn reset(bytes_processed: usize) -> Self {
    Self {
      action: PostIoAction::Reset,
      bytes_processed,
      end_stream_read: false,
    }
  }
}

impl From<IoResult> for abi::envoy_dynamic_module_type_transport_socket_io_result {
  fn from(value: IoResult) -> Self {
    Self {
      action: value.action.into(),
      bytes_processed: value.bytes_processed as u64,
      end_stream_read: value.end_stream_read,
    }
  }
}

impl From<abi::envoy_dynamic_module_type_transport_socket_io_result> for IoResult {
  fn from(value: abi::envoy_dynamic_module_type_transport_socket_io_result) -> Self {
    Self {
      action: value.action.into(),
      bytes_processed: value.bytes_processed as usize,
      end_stream_read: value.end_stream_read,
    }
  }
}

impl From<PostIoAction> for abi::envoy_dynamic_module_type_transport_socket_post_io_action {
  fn from(value: PostIoAction) -> Self {
    match value {
      PostIoAction::KeepOpen => {
        abi::envoy_dynamic_module_type_transport_socket_post_io_action::KeepOpen
      },
      PostIoAction::Close => abi::envoy_dynamic_module_type_transport_socket_post_io_action::Close,
      PostIoAction::Reset => abi::envoy_dynamic_module_type_transport_socket_post_io_action::Reset,
    }
  }
}

impl From<abi::envoy_dynamic_module_type_transport_socket_post_io_action> for PostIoAction {
  fn from(value: abi::envoy_dynamic_module_type_transport_socket_post_io_action) -> Self {
    match value {
      abi::envoy_dynamic_module_type_transport_socket_post_io_action::KeepOpen => {
        PostIoAction::KeepOpen
      },
      abi::envoy_dynamic_module_type_transport_socket_post_io_action::Close => PostIoAction::Close,
      abi::envoy_dynamic_module_type_transport_socket_post_io_action::Reset => PostIoAction::Reset,
    }
  }
}

/// Outcome of a raw socket read or write performed via an [`EnvoyTransportSocket`] I/O method.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum IoStatus {
  /// Bytes were transferred. For a read of a non-zero length, zero bytes means the peer closed the
  /// read side.
  Success,
  /// The socket would block. The caller should stop and retry later.
  Again,
  /// The operation failed. The caller should close the connection.
  Error,
}

impl From<abi::envoy_dynamic_module_type_transport_socket_io_status> for IoStatus {
  fn from(value: abi::envoy_dynamic_module_type_transport_socket_io_status) -> Self {
    match value {
      abi::envoy_dynamic_module_type_transport_socket_io_status::Success => IoStatus::Success,
      abi::envoy_dynamic_module_type_transport_socket_io_status::Again => IoStatus::Again,
      abi::envoy_dynamic_module_type_transport_socket_io_status::Error => IoStatus::Error,
    }
  }
}

/// Connection lifecycle events forwarded through the transport socket surface.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ConnectionEvent {
  RemoteClose,
  LocalClose,
  Connected,
  ConnectedZeroRtt,
}

impl From<ConnectionEvent> for abi::envoy_dynamic_module_type_network_connection_event {
  fn from(value: ConnectionEvent) -> Self {
    match value {
      ConnectionEvent::RemoteClose => {
        abi::envoy_dynamic_module_type_network_connection_event::RemoteClose
      },
      ConnectionEvent::LocalClose => {
        abi::envoy_dynamic_module_type_network_connection_event::LocalClose
      },
      ConnectionEvent::Connected => {
        abi::envoy_dynamic_module_type_network_connection_event::Connected
      },
      ConnectionEvent::ConnectedZeroRtt => {
        abi::envoy_dynamic_module_type_network_connection_event::ConnectedZeroRtt
      },
    }
  }
}

impl From<abi::envoy_dynamic_module_type_network_connection_event> for ConnectionEvent {
  fn from(value: abi::envoy_dynamic_module_type_network_connection_event) -> Self {
    match value {
      abi::envoy_dynamic_module_type_network_connection_event::RemoteClose => {
        ConnectionEvent::RemoteClose
      },
      abi::envoy_dynamic_module_type_network_connection_event::LocalClose => {
        ConnectionEvent::LocalClose
      },
      abi::envoy_dynamic_module_type_network_connection_event::Connected => {
        ConnectionEvent::Connected
      },
      abi::envoy_dynamic_module_type_network_connection_event::ConnectedZeroRtt => {
        ConnectionEvent::ConnectedZeroRtt
      },
    }
  }
}

/// Envoy-side operations available to an in-module transport socket implementation.
#[cfg_attr(any(test, feature = "mock"), automock)]
pub trait EnvoyTransportSocket {
  /// Reads raw bytes from the underlying socket into `buffer`. Returns the status and the number of
  /// bytes read. When `buffer` is non-empty, a `Success` status with zero bytes means the peer
  /// closed the read side.
  fn io_read(&self, buffer: &mut [u8]) -> (IoStatus, usize);
  /// Writes raw bytes to the underlying socket from `data`. Returns the status and the number of
  /// bytes written.
  fn io_write(&self, data: &[u8]) -> (IoStatus, usize);
  /// Reads at most `max_length` raw bytes from the underlying socket into the read buffer without
  /// an intermediate copy. Returns the status and the number of bytes read. When `max_length` is
  /// non-zero, a `Success` status with zero bytes means the peer closed the read side. When the
  /// peer reset the connection, the status is `Error` and a `Close` returned afterwards closes the
  /// connection as reset by the peer. This is only valid within [`TransportSocket::on_do_read`].
  fn io_read_to_read_buffer(&self, max_length: usize) -> (IoStatus, usize);
  /// Writes bytes from the write buffer to the underlying socket and drains the bytes written.
  /// Returns the status and the number of bytes written, which is zero with a `Success` status
  /// when the write buffer is empty. When the peer reset the connection, the status is `Error` and
  /// a `Close` returned afterwards closes the connection as reset by the peer. This is only valid
  /// within [`TransportSocket::on_do_write`].
  fn io_write_from_write_buffer(&self) -> (IoStatus, usize);
  /// Shuts down the write side of the underlying socket so the peer observes end of stream.
  fn io_shutdown_write(&self);
  /// Returns the native OS file descriptor of the underlying socket, or `None` when unavailable.
  /// The descriptor is owned by Envoy and is only valid while the connection is open, so the module
  /// must not close it.
  fn get_fd(&self) -> Option<i32>;
  /// Appends `data` to the read buffer.
  fn read_buffer_add(&self, data: &[u8]);
  /// Appends the current contents of the write buffer to `out`.
  fn copy_write_buffer(&self, out: &mut Vec<u8>);
  /// Drains `length` bytes from the start of the write buffer.
  fn write_buffer_drain(&self, length: usize);
  /// Returns the number of bytes currently queued in the write buffer.
  fn write_buffer_length(&self) -> usize;
  /// Raises `event` on the underlying connection.
  fn raise_event(&self, event: ConnectionEvent);
  /// Returns whether Envoy expects the read buffer to be drained for flow-control reasons.
  fn should_drain_read_buffer(&self) -> bool;
  /// Requests that a future event-loop iteration schedules a read. It is a no-op while the
  /// connection is connecting or once it is closed.
  fn set_is_readable(&self);
  /// Schedules a write on a future event-loop iteration. A module calls this when it defers
  /// buffered bytes for its own reasons rather than because the socket reported it would block. It
  /// is a no-op while the connection is connecting or once it is closed.
  fn set_is_writable(&self);
  /// Hands this socket and `peer`, the Envoy pointer of its paired transport socket on the other
  /// side of the proxy, to an engine-run splice pump. The engine splices the upload and reads the
  /// download of a kernel TLS upstream with recvmsg. Both connections need empty Envoy buffers, and
  /// the module must hold no pending bytes. After this returns `true` neither socket receives
  /// `on_do_read` or `on_do_write`, and the module must not do I/O on either socket, including in
  /// `on_close`. It returns `false` and leaves both connections on their buffered path when the
  /// splice cannot start.
  fn start_splice(&self, peer: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr) -> bool;
  /// Requests that the connection flush its write buffer, for example after queuing handshake
  /// bytes outside of a write step.
  fn flush_write_buffer(&self);
  /// Returns the remote (peer) address as `(address, port)`. The address is empty when unavailable.
  fn get_remote_address(&self) -> (String, u32);
  /// Returns the local address as `(address, port)`. The address is empty when unavailable.
  fn get_local_address(&self) -> (String, u32);
  /// Returns the unique ID of the connection, or `None` when unavailable.
  fn get_connection_id(&self) -> Option<u64>;
  /// Returns the ID of the upstream connection recorded in the stream info of the connection, or
  /// `None` when none is recorded. The TCP proxy records it on the downstream connection once the
  /// upstream connection is ready. When the TCP proxy tunnels over HTTP, that connection also
  /// carries HTTP framing and other streams. When it races several upstream addresses, the ID
  /// belongs to the connection that wraps the attempts.
  fn get_upstream_connection_id(&self) -> Option<u64>;
  /// Adds bytes that the module moved through the underlying socket outside the read and write
  /// buffers, for example with splice(2), to the stream info of the connection. On a TCP proxy
  /// downstream connection they also count as downstream wire bytes and, in the other direction,
  /// as upstream wire bytes, like the bytes the TCP proxy relays. A module also reports these
  /// bytes in `bytes_processed`, which feeds the connection stats and, for writes, resets the TCP
  /// proxy idle timer.
  fn add_wire_bytes(&self, bytes_received: u64, bytes_sent: u64);
}

/// Envoy transport socket handle implemented with ABI callbacks into Envoy.
pub struct EnvoyTransportSocketImpl {
  raw: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
}

impl EnvoyTransportSocketImpl {
  /// Wraps an Envoy-provided transport socket pointer.
  pub fn new(raw: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr) -> Self {
    Self { raw }
  }

  /// Returns the wrapped Envoy transport socket pointer. It stays valid on this worker thread until
  /// the transport socket is destroyed.
  pub fn envoy_ptr(&self) -> abi::envoy_dynamic_module_type_transport_socket_envoy_ptr {
    self.raw
  }

  /// Shared body for the local and remote address callbacks.
  fn get_address(
    &self,
    callback: unsafe extern "C" fn(
      abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
      *mut abi::envoy_dynamic_module_type_envoy_buffer,
      *mut u32,
    ) -> bool,
  ) -> (String, u32) {
    let mut address = abi::envoy_dynamic_module_type_envoy_buffer {
      ptr: std::ptr::null(),
      length: 0,
    };
    let mut port: u32 = 0;
    let available = unsafe { callback(self.raw, &mut address, &mut port) };
    if !available || address.length == 0 || address.ptr.is_null() {
      return (String::new(), 0);
    }
    let address =
      unsafe { crate::ffi_helpers::str_lossy_from_raw(address.ptr as *const u8, address.length) };
    (address.into_owned(), port)
  }

  /// Shared body for the connection ID callbacks.
  fn get_connection_id_with(
    &self,
    callback: unsafe extern "C" fn(
      abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
      *mut u64,
    ) -> bool,
  ) -> Option<u64> {
    let mut connection_id: u64 = 0;
    if unsafe { callback(self.raw, &mut connection_id) } {
      Some(connection_id)
    } else {
      None
    }
  }
}

impl EnvoyTransportSocket for EnvoyTransportSocketImpl {
  fn io_read(&self, buffer: &mut [u8]) -> (IoStatus, usize) {
    let mut bytes_read: usize = 0;
    let status = unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_io_read(
        self.raw,
        buffer.as_mut_ptr().cast(),
        buffer.len(),
        &mut bytes_read,
      )
    };
    (status.into(), bytes_read)
  }

  fn io_write(&self, data: &[u8]) -> (IoStatus, usize) {
    let mut bytes_written: usize = 0;
    let status = unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_io_write(
        self.raw,
        data.as_ptr().cast(),
        data.len(),
        &mut bytes_written,
      )
    };
    (status.into(), bytes_written)
  }

  fn io_read_to_read_buffer(&self, max_length: usize) -> (IoStatus, usize) {
    let mut bytes_read: usize = 0;
    let status = unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_io_read_to_read_buffer(
        self.raw,
        max_length,
        &mut bytes_read,
      )
    };
    (status.into(), bytes_read)
  }

  fn io_write_from_write_buffer(&self) -> (IoStatus, usize) {
    let mut bytes_written: usize = 0;
    let status = unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_io_write_from_write_buffer(
        self.raw,
        &mut bytes_written,
      )
    };
    (status.into(), bytes_written)
  }

  fn io_shutdown_write(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_io_shutdown_write(self.raw);
    }
  }

  fn get_fd(&self) -> Option<i32> {
    let fd = unsafe { abi::envoy_dynamic_module_callback_transport_socket_get_fd(self.raw) };
    if fd < 0 {
      None
    } else {
      Some(fd)
    }
  }

  fn read_buffer_add(&self, data: &[u8]) {
    if data.is_empty() {
      return;
    }
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_read_buffer_add(
        self.raw,
        data.as_ptr().cast(),
        data.len(),
      );
    }
  }

  fn copy_write_buffer(&self, out: &mut Vec<u8>) {
    copy_write_buffer_slices(out, |slices, count| unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_write_buffer_get_slices(
        self.raw, slices, count,
      );
    });
  }

  fn write_buffer_drain(&self, length: usize) {
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_write_buffer_drain(self.raw, length);
    }
  }

  fn write_buffer_length(&self) -> usize {
    unsafe { abi::envoy_dynamic_module_callback_transport_socket_write_buffer_length(self.raw) }
  }

  fn raise_event(&self, event: ConnectionEvent) {
    let abi_event: abi::envoy_dynamic_module_type_network_connection_event = event.into();
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_raise_event(self.raw, abi_event);
    }
  }

  fn should_drain_read_buffer(&self) -> bool {
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_should_drain_read_buffer(self.raw)
    }
  }

  fn set_is_readable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_set_is_readable(self.raw);
    }
  }

  fn set_is_writable(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_set_is_writable(self.raw);
    }
  }

  // `peer` is an opaque Envoy handle passed back to Envoy, never dereferenced in Rust.
  #[allow(clippy::not_unsafe_ptr_arg_deref)]
  fn start_splice(&self, peer: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr) -> bool {
    unsafe { abi::envoy_dynamic_module_callback_transport_socket_start_splice(self.raw, peer) }
  }

  fn flush_write_buffer(&self) {
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_flush_write_buffer(self.raw);
    }
  }

  fn get_remote_address(&self) -> (String, u32) {
    self.get_address(abi::envoy_dynamic_module_callback_transport_socket_get_remote_address)
  }

  fn get_local_address(&self) -> (String, u32) {
    self.get_address(abi::envoy_dynamic_module_callback_transport_socket_get_local_address)
  }

  fn get_connection_id(&self) -> Option<u64> {
    self
      .get_connection_id_with(abi::envoy_dynamic_module_callback_transport_socket_get_connection_id)
  }

  fn get_upstream_connection_id(&self) -> Option<u64> {
    self.get_connection_id_with(
      abi::envoy_dynamic_module_callback_transport_socket_get_upstream_connection_id,
    )
  }

  fn add_wire_bytes(&self, bytes_received: u64, bytes_sent: u64) {
    unsafe {
      abi::envoy_dynamic_module_callback_transport_socket_add_wire_bytes(
        self.raw,
        bytes_received,
        bytes_sent,
      );
    }
  }
}

/// In-module factory configuration for transport sockets created from this module.
///
/// This trait must be implemented by the module. Implementations must be `Sync` since they are
/// accessed from worker threads.
pub trait TransportSocketFactoryConfig<ETS: EnvoyTransportSocket + ?Sized>: Sync {
  /// Creates a new transport socket instance for a connection.
  fn new_transport_socket(&self, envoy: &mut ETS) -> Box<dyn TransportSocket<ETS>>;
}

/// In-module transport socket instance for a single connection.
///
/// All the event hooks are called on the same thread as the one that the [`TransportSocket`] is
/// created via the [`TransportSocketFactoryConfig::new_transport_socket`] method.
///
/// Every hook takes `&self`, since Envoy can call a hook again on the same socket while an earlier
/// hook is still running. [`EnvoyTransportSocket::flush_write_buffer`] makes Envoy call
/// [`TransportSocket::on_do_write`] before it returns, and so does
/// [`EnvoyTransportSocket::raise_event`] with [`ConnectionEvent::Connected`], when the write buffer
/// holds bytes. A close that Envoy starts can reach [`TransportSocket::on_close`] and
/// [`TransportSocket::on_do_write`] the same way. A module keeps the state that its hooks change in
/// a [`Cell`](std::cell::Cell) or a [`RefCell`](std::cell::RefCell), and holds no borrow of that
/// state across `flush_write_buffer`, `raise_event` or a call that closes the connection, so a
/// nested hook does not find it borrowed. A nested hook that does panics, which the SDK turns into
/// a close of the connection for [`TransportSocket::on_do_read`] and
/// [`TransportSocket::on_do_write`], and logs for the others.
pub trait TransportSocket<ETS: EnvoyTransportSocket + ?Sized> {
  /// Called when Envoy installs callbacks on the transport socket.
  fn on_set_callbacks(&self, envoy: &mut ETS);
  /// Called when the transport reports that the connection is established.
  fn on_connected(&self, envoy: &mut ETS);
  /// Performs a read/decrypt step into the read buffer.
  fn on_do_read(&self, envoy: &mut ETS) -> IoResult;
  /// Performs an encrypt/write step from the write buffer.
  fn on_do_write(&self, envoy: &mut ETS, end_stream: bool) -> IoResult;
  /// Called when the transport socket is closed. When `abort_reset` is true the connection is being
  /// torn down with a TCP reset and any graceful shutdown should be skipped.
  fn on_close(&self, envoy: &mut ETS, event: ConnectionEvent, abort_reset: bool);
  /// Returns the negotiated application protocol, if any.
  fn get_protocol(&self, envoy: &mut ETS) -> String;
  /// Returns a human-readable failure reason, if any.
  fn get_failure_reason(&self, envoy: &mut ETS) -> String;
  /// Returns whether the socket may flush and close.
  fn can_flush_close(&self, envoy: &mut ETS) -> bool;
  /// Instructs the socket to begin using secure transport, as used by the STARTTLS pattern. Returns
  /// whether the socket switched to secure transport. Sockets that do not support this return
  /// false.
  fn start_secure_transport(&self, envoy: &mut ETS) -> bool;
}

// Internal Implementation Types

thread_local! {
  static GET_PROTOCOL_BUF: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) };
  static GET_FAILURE_REASON_BUF: RefCell<Vec<u8>> = const { RefCell::new(Vec::new()) };
}

/// Wraps an in-module transport socket instance for use in FFI callbacks.
///
/// The hooks only ever take a shared reference to it, since Envoy can re-enter a hook of the same
/// socket from inside another one.
struct TransportSocketWrapper {
  socket: Box<dyn TransportSocket<EnvoyTransportSocketImpl>>,
}

fn fill_string_buffer_out(
  tls: &'static std::thread::LocalKey<RefCell<Vec<u8>>>,
  dst: *mut abi::envoy_dynamic_module_type_module_buffer,
  value: &str,
) {
  if dst.is_null() {
    return;
  }
  tls.with(|cell| {
    let mut buf = cell.borrow_mut();
    buf.clear();
    buf.extend_from_slice(value.as_bytes());
    let filled = bytes_to_module_buffer(buf.as_slice());
    unsafe {
      *dst = filled;
    }
  });
}

// Transport Socket Event Hook Implementations

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_factory_config_new(
    _config_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_factory_config_envoy_ptr,
    socket_name: abi::envoy_dynamic_module_type_envoy_buffer,
    socket_config: abi::envoy_dynamic_module_type_envoy_buffer,
    is_upstream: bool,
  ) -> abi::envoy_dynamic_module_type_transport_socket_factory_config_module_ptr {
    let name_bytes = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(socket_name.ptr as *const u8, socket_name.length)
    };
    let name_str = match std::str::from_utf8(name_bytes) {
      Ok(s) => s,
      Err(_) => {
        crate::envoy_log_error!("transport socket factory config: socket_name is not valid UTF-8.");
        return std::ptr::null();
      },
    };
    let config_slice = unsafe {
      crate::ffi_helpers::slice_from_raw_or_empty(
        socket_config.ptr as *const u8,
        socket_config.length,
      )
    };
    let Some(new_config_fn) = crate::NEW_TRANSPORT_SOCKET_FACTORY_CONFIG_FUNCTION.get() else {
      crate::envoy_log_error!(
        "transport socket factory config function not registered; ensure \
         declare_all_init_functions! includes transport_socket."
      );
      return std::ptr::null();
    };
    match new_config_fn(name_str, config_slice, is_upstream) {
      Some(config) => wrap_into_c_void_ptr!(config),
      None => std::ptr::null(),
    }
  }
  on_panic = std::ptr::null()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_factory_config_destroy(
    factory_config_ptr: abi::envoy_dynamic_module_type_transport_socket_factory_config_module_ptr,
  ) {
    drop_wrapped_c_void_ptr!(
      factory_config_ptr,
      TransportSocketFactoryConfig<EnvoyTransportSocketImpl>
    );
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_new(
    factory_config_ptr: abi::envoy_dynamic_module_type_transport_socket_factory_config_module_ptr,
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
  ) -> abi::envoy_dynamic_module_type_transport_socket_module_ptr {
    let config = factory_config_ptr
      as *const *const dyn TransportSocketFactoryConfig<EnvoyTransportSocketImpl>;
    let config = unsafe { &**config };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    let socket = config.new_transport_socket(&mut envoy);
    let wrapper = Box::new(TransportSocketWrapper { socket });
    Box::into_raw(wrapper) as abi::envoy_dynamic_module_type_transport_socket_module_ptr
  }
  on_panic = std::ptr::null()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_destroy(
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
  ) {
    let wrapper = transport_socket_module_ptr as *mut TransportSocketWrapper;
    let _ = unsafe { Box::from_raw(wrapper) };
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_set_callbacks(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
  ) {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    wrapper.socket.on_set_callbacks(&mut envoy);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_on_connected(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
  ) {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    wrapper.socket.on_connected(&mut envoy);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_do_read(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
  ) -> abi::envoy_dynamic_module_type_transport_socket_io_result {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    let io = wrapper.socket.on_do_read(&mut envoy);
    io.into()
  }
  on_panic = IoResult::close(0, false).into()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_do_write(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
    end_stream: bool,
  ) -> abi::envoy_dynamic_module_type_transport_socket_io_result {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    let io = wrapper.socket.on_do_write(&mut envoy, end_stream);
    io.into()
  }
  on_panic = IoResult::close(0, false).into()
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_close(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
    event: abi::envoy_dynamic_module_type_network_connection_event,
    abort_reset: bool,
  ) {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    wrapper
      .socket
      .on_close(&mut envoy, event.into(), abort_reset);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_get_protocol(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
    result: *mut abi::envoy_dynamic_module_type_module_buffer,
  ) {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    let s = wrapper.socket.get_protocol(&mut envoy);
    fill_string_buffer_out(&GET_PROTOCOL_BUF, result, &s);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_get_failure_reason(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
    result: *mut abi::envoy_dynamic_module_type_module_buffer,
  ) {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    let s = wrapper.socket.get_failure_reason(&mut envoy);
    fill_string_buffer_out(&GET_FAILURE_REASON_BUF, result, &s);
  }
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_can_flush_close(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
  ) -> bool {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    wrapper.socket.can_flush_close(&mut envoy)
  }
  on_panic = false
}

ffi_export! {
  /// # Safety
  ///
  /// This is an FFI function called by Envoy. All pointer arguments must be valid as guaranteed
  /// by the Envoy dynamic module ABI.
  unsafe fn envoy_dynamic_module_on_transport_socket_start_secure_transport(
    transport_socket_envoy_ptr: abi::envoy_dynamic_module_type_transport_socket_envoy_ptr,
    transport_socket_module_ptr: abi::envoy_dynamic_module_type_transport_socket_module_ptr,
  ) -> bool {
    let wrapper = unsafe { &*(transport_socket_module_ptr as *const TransportSocketWrapper) };
    let mut envoy = EnvoyTransportSocketImpl::new(transport_socket_envoy_ptr);
    wrapper.socket.start_secure_transport(&mut envoy)
  }
  on_panic = false
}

#[cfg(test)]
mod tests {
  use super::*;

  // A stable buffer read as slices spelling substrings of "abcde".
  static SLICE_BYTES: [u8; 5] = *b"abcde";

  // Builds a slice getter that reports the slice count on the sizing call and fills the descriptors
  // on the fill call. Each descriptor is an (offset, length) window into `SLICE_BYTES`.
  fn slice_getter(
    descriptors: &[(usize, usize)],
  ) -> impl Fn(*mut abi::envoy_dynamic_module_type_envoy_buffer, *mut usize) + '_ {
    move |slices, count| {
      if slices.is_null() {
        unsafe { *count = descriptors.len() };
        return;
      }
      for (i, (offset, length)) in descriptors.iter().enumerate() {
        unsafe {
          *slices.add(i) = abi::envoy_dynamic_module_type_envoy_buffer {
            ptr: SLICE_BYTES.as_ptr().add(*offset) as _,
            length: *length,
          };
        }
      }
      unsafe { *count = descriptors.len() };
    }
  }

  // Slices of differing lengths reassemble in order, exercising the summed output pre-sizing.
  #[test]
  fn copy_write_buffer_slices_concatenates_varying_length_slices() {
    let mut out = Vec::new();
    copy_write_buffer_slices(&mut out, slice_getter(&[(0, 2), (2, 1), (2, 3)]));
    assert_eq!(out, b"abccde".to_vec());
  }

  // An empty write buffer appends nothing and never asks for slice descriptors.
  #[test]
  fn copy_write_buffer_slices_skips_empty() {
    let mut out = vec![b'x'];
    copy_write_buffer_slices(&mut out, slice_getter(&[]));
    assert_eq!(out, vec![b'x']);
  }

  // A smaller copy after a larger one reuses the scratch and sees only its own slices.
  #[test]
  fn copy_write_buffer_slices_reuses_scratch() {
    let mut large = Vec::new();
    copy_write_buffer_slices(&mut large, slice_getter(&[(0, 1); 40]));
    assert_eq!(large, vec![b'a'; 40]);
    let mut small = Vec::new();
    copy_write_buffer_slices(&mut small, slice_getter(&[(0, 2), (2, 3)]));
    assert_eq!(small, b"abcde".to_vec());
  }
}
