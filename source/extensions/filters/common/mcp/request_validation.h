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

// Returns whether Accept includes both "application/json" and "text/event-stream", or "*/*".
bool isValidMcpPostAccept(const Http::RequestHeaderMap& headers);

// Returns whether the request headers satisfy MCP Streamable HTTP POST preconditions:
// method is POST, Content-Type is application/json, and Accept covers both application/json and
// text/event-stream (or */*).
bool isValidMcpPostRequest(const Http::RequestHeaderMap& headers);

} // namespace Mcp
} // namespace Common
} // namespace Filters
} // namespace Extensions
} // namespace Envoy
