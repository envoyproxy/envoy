#pragma once

// The JA4 fingerprinter moved to source/common/tls so that QUIC can use it as well. This alias
// keeps the existing include path and name working.
#include "source/common/tls/ja4_fingerprint.h"

namespace Envoy {
namespace Extensions {
namespace ListenerFilters {
namespace TlsInspector {

using JA4Fingerprinter = TransportSockets::Tls::JA4Fingerprinter;

} // namespace TlsInspector
} // namespace ListenerFilters
} // namespace Extensions
} // namespace Envoy
