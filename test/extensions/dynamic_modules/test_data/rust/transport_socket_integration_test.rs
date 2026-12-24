//! Reference transport socket module used by the dynamic module transport socket integration test.
//!
//! It applies a symmetric XOR transform to the raw connection bytes. The same transform runs on
//! both reads and writes, so a peer that echoes the transformed bytes observes the original
//! plaintext. A zero key behaves as a passthrough. On connect it validates the native socket
//! descriptor. The "tls_options" socket is a passthrough that reads its TLS options when it is
//! created and writes them as one line to the peer on connect, before any proxied bytes.

use envoy_proxy_dynamic_modules_rust_sdk::*;
use std::cell::{Cell, RefCell};

declare_transport_socket_init_functions!(init, new_transport_socket_factory_config_fn);

// Matches Envoy's default per-read size so the read loop drains the socket in one pass.
const READ_CHUNK_SIZE: usize = 16384;
// Used when the "xor" socket is configured without an explicit key.
const DEFAULT_XOR_KEY: u8 = 0x5a;

/// This implements the [`envoy_proxy_dynamic_modules_rust_sdk::ProgramInitFunction`] signature.
fn init() -> bool {
  true
}

/// This implements the
/// [`envoy_proxy_dynamic_modules_rust_sdk::NewTransportSocketFactoryConfigFunction`] signature.
fn new_transport_socket_factory_config_fn<ETS: EnvoyTransportSocket>(
  name: &str,
  config: &[u8],
  _is_upstream: bool,
) -> Option<Box<dyn TransportSocketFactoryConfig<ETS>>> {
  match name {
    "passthrough" => Some(Box::new(XorTransportSocketConfig {
      key: 0,
      report_tls_options: false,
    })),
    "xor" => {
      let key = config.first().copied().unwrap_or(DEFAULT_XOR_KEY);
      Some(Box::new(XorTransportSocketConfig {
        key,
        report_tls_options: false,
      }))
    },
    "tls_options" => Some(Box::new(XorTransportSocketConfig {
      key: 0,
      report_tls_options: true,
    })),
    _ => None,
  }
}

struct XorTransportSocketConfig {
  key: u8,
  report_tls_options: bool,
}

fn join_buffers(buffers: &[EnvoyBuffer]) -> String {
  buffers
    .iter()
    .map(|buffer| String::from_utf8_lossy(buffer.as_slice()))
    .collect::<Vec<_>>()
    .join("|")
}

// Reads the TLS options as a module does when it creates its socket, and renders them as the line
// the integration test expects.
fn tls_options_line<ETS: EnvoyTransportSocket>(envoy: &ETS) -> Vec<u8> {
  let server_name = envoy
    .get_server_name_override()
    .map(|name| String::from_utf8_lossy(name.as_slice()).into_owned())
    .unwrap_or_default();
  format!(
    "sni={};sans={};alpn={};fallback={}\n",
    server_name,
    join_buffers(&envoy.get_verify_subject_alt_names_override()),
    join_buffers(&envoy.get_alpn_override()),
    join_buffers(&envoy.get_alpn_fallback()),
  )
  .into_bytes()
}

impl<ETS: EnvoyTransportSocket> TransportSocketFactoryConfig<ETS> for XorTransportSocketConfig {
  fn new_transport_socket(&self, envoy: &mut ETS) -> Box<dyn TransportSocket<ETS>> {
    let tls_options_line = if self.report_tls_options {
      tls_options_line(envoy)
    } else {
      Vec::new()
    };
    Box::new(XorTransportSocket {
      key: self.key,
      tls_options_line,
      write_shutdown: Cell::new(false),
      write_scratch: RefCell::new(Vec::new()),
      failure_reason: RefCell::new(String::new()),
    })
  }
}

// Envoy re-enters a hook of this socket from inside another one: `on_connected` flushes the write
// buffer, which runs `on_do_write` on the same socket. So every hook takes `&self`, the state that
// the hooks change sits in cells, and no borrow is held across a call into Envoy that can re-enter.
struct XorTransportSocket {
  key: u8,
  // Written to the peer on connect, before any proxied bytes. Empty for the other sockets.
  tls_options_line: Vec<u8>,
  write_shutdown: Cell<bool>,
  write_scratch: RefCell<Vec<u8>>,
  // Last I/O failure, surfaced through get_failure_reason like a real secure transport.
  failure_reason: RefCell<String>,
}

fn apply_xor(bytes: &mut [u8], key: u8) {
  if key == 0 {
    return;
  }
  for b in bytes {
    *b ^= key;
  }
}

impl<ETS: EnvoyTransportSocket> TransportSocket<ETS> for XorTransportSocket {
  fn on_set_callbacks(&self, _envoy: &mut ETS) {}

  fn on_connected(&self, envoy: &mut ETS) {
    // A real secure transport finishes its handshake here. Mirror that by validating the native
    // socket descriptor (which a transport such as kTLS needs for setsockopt), inspecting the
    // connection endpoints, and flushing any buffered output before signaling readiness.
    if envoy.get_fd().is_none() {
      *self.failure_reason.borrow_mut() = "missing socket fd".to_string();
    }
    let mut written = 0;
    while written < self.tls_options_line.len() {
      match envoy.io_write(&self.tls_options_line[written ..]) {
        (IoStatus::Success, n) if n > 0 => written += n,
        _ => {
          *self.failure_reason.borrow_mut() = "tls options write error".to_string();
          break;
        },
      }
    }
    let (remote, _) = envoy.get_remote_address();
    let (local, _) = envoy.get_local_address();
    if !remote.is_empty() && !local.is_empty() {
      envoy.flush_write_buffer();
    }
    envoy.raise_event(ConnectionEvent::Connected);
  }

  fn on_do_read(&self, envoy: &mut ETS) -> IoResult {
    let mut total = 0;
    let mut buffer = [0u8; READ_CHUNK_SIZE];
    loop {
      let (status, n) = envoy.io_read(&mut buffer);
      match status {
        IoStatus::Success => {
          if n == 0 {
            return IoResult::keep_open(total, true);
          }
          apply_xor(&mut buffer[.. n], self.key);
          envoy.read_buffer_add(&buffer[.. n]);
          total += n;
          if envoy.should_drain_read_buffer() {
            envoy.set_is_readable();
            return IoResult::keep_open(total, false);
          }
        },
        IoStatus::Again => return IoResult::keep_open(total, false),
        IoStatus::Error => {
          *self.failure_reason.borrow_mut() = "read error".to_string();
          return IoResult::close(total, false);
        },
      }
    }
  }

  fn on_do_write(&self, envoy: &mut ETS, end_stream: bool) -> IoResult {
    // Snapshot and transform the whole write buffer once. The transform is byte-for-byte, so the
    // number of bytes to send equals the length Envoy reports for its write buffer. The scratch is
    // borrowed for the whole step, which makes no call that re-enters this socket.
    let pending = envoy.write_buffer_length();
    let mut scratch = self.write_scratch.borrow_mut();
    scratch.clear();
    envoy.copy_write_buffer(&mut scratch);
    apply_xor(&mut scratch, self.key);

    let mut written = 0;
    let action = loop {
      if written == pending {
        if end_stream && !self.write_shutdown.get() {
          envoy.io_shutdown_write();
          self.write_shutdown.set(true);
        }
        break PostIoAction::KeepOpen;
      }
      let (status, n) = envoy.io_write(&scratch[written ..]);
      match status {
        IoStatus::Success => {
          if n == 0 {
            break PostIoAction::KeepOpen;
          }
          written += n;
        },
        IoStatus::Again => break PostIoAction::KeepOpen,
        IoStatus::Error => {
          *self.failure_reason.borrow_mut() = "write error".to_string();
          break PostIoAction::Close;
        },
      }
    };
    envoy.write_buffer_drain(written);
    IoResult {
      action,
      bytes_processed: written,
      end_stream_read: false,
    }
  }

  fn on_close(&self, _envoy: &mut ETS, _event: ConnectionEvent, _abort_reset: bool) {}

  fn get_protocol(&self, _envoy: &mut ETS) -> String {
    // A configured (non-zero key) socket reports a negotiated protocol name, mirroring how a secure
    // transport surfaces its ALPN result. The passthrough socket negotiates nothing.
    if self.key != 0 {
      "xor".to_string()
    } else {
      String::new()
    }
  }

  fn get_failure_reason(&self, _envoy: &mut ETS) -> String {
    self.failure_reason.borrow().clone()
  }

  fn can_flush_close(&self, _envoy: &mut ETS) -> bool {
    true
  }

  fn start_secure_transport(&self, _envoy: &mut ETS) -> bool {
    // The XOR transform stands in for the secure layer, so a configured (non-zero) key reports
    // that secure transport is active. The passthrough socket reports false.
    self.key != 0
  }
}
