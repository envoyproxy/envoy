#pragma once

#include "envoy/http/header_map.h"

namespace Envoy {
namespace Extensions {
namespace Filters {
namespace Common {
namespace Mcp {

// Returns whether Content-Type is "application/json" (case-insensitively), optionally followed by
// parameters or coalesced values (';', ' ', '\t', or ','). Rejects related but distinct media
// types such as "application/json-patch+json".
bool isValidMcpPostContentType(const Http::RequestHeaderMap& headers);

// Returns whether Accept permits both "application/json" and "text/event-stream" per RFC 9110
// Section 12.5.1, matching media ranges case-insensitively across exact types, type wildcards
// ("application/*", "text/*"), and "*/*", honoring specificity (*/* < type/* < type/subtype) and
// rejecting q=0 or malformed q values.
bool isValidMcpPostAccept(const Http::RequestHeaderMap& headers);

// Returns whether the request headers satisfy MCP Streamable HTTP POST preconditions:
// method is POST, Content-Type is valid MCP JSON, and Accept permits both application/json and
// text/event-stream.
bool isValidMcpPostRequest(const Http::RequestHeaderMap& headers);

} // namespace Mcp
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
