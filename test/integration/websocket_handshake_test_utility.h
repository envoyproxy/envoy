#pragma once

#include "envoy/http/codec.h"
#include "envoy/http/header_map.h"

#include "source/common/http/headers.h"
#include "source/common/http/utility.h"
#include "source/common/websocket/handshake.h"

#include "test/test_common/utility.h"

#include "gtest/gtest.h"

namespace Envoy {

// Adds the Sec-WebSocket-Key an RFC 6455 client sends. RFC 8441 (HTTP/2 and HTTP/3) clients have
// no key, so Envoy generates one when it downgrades their extended CONNECT to an HTTP/1.1 upgrade.
inline Http::TestRequestHeaderMapImpl
withClientWebSocketKey(Http::CodecType downstream_protocol,
                       Http::TestRequestHeaderMapImpl request_headers) {
  if (downstream_protocol == Http::CodecType::HTTP1 &&
      Http::Utility::isWebSocketUpgradeRequest(request_headers)) {
    request_headers.setCopy(Http::Headers::get().SecWebSocketKey, "dGhlIHNhbXBsZSBub25jZQ==");
  }
  return request_headers;
}

// Adds the Sec-WebSocket-Accept an RFC 6455 server sends for the request's key. RFC 8441 (HTTP/2
// and HTTP/3) servers never send one.
inline Http::TestResponseHeaderMapImpl
withWebSocketAccept(Http::CodecType upstream_protocol,
                    const Http::RequestHeaderMap& request_headers,
                    Http::TestResponseHeaderMapImpl response_headers) {
  const auto keys = request_headers.get(Http::Headers::get().SecWebSocketKey);
  if (upstream_protocol != Http::CodecType::HTTP1 || keys.size() != 1) {
    return response_headers;
  }
  response_headers.setCopy(Http::Headers::get().SecWebSocketAccept,
                           WebSocket::computeAccept(keys[0]->value().getStringView()));
  return response_headers;
}

// Removes the Sec-WebSocket-Key Envoy's HTTP/1.1 upstream codec generated because the original
// request had none.
inline void removeGeneratedWebSocketKey(Http::RequestHeaderMap& proxied_request_headers,
                                        const Http::RequestHeaderMap& original_request_headers,
                                        Http::CodecType upstream_protocol) {
  if (!Http::Utility::isWebSocketUpgradeRequest(original_request_headers) ||
      !original_request_headers.get(Http::Headers::get().SecWebSocketKey).empty()) {
    return;
  }
  EXPECT_EQ(proxied_request_headers.get(Http::Headers::get().SecWebSocketKey).size(),
            upstream_protocol == Http::CodecType::HTTP1 ? 1 : 0);
  proxied_request_headers.remove(Http::Headers::get().SecWebSocketKey);
}

} // namespace Envoy
