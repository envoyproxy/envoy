Fixed the MCP router adjusting the ``content-length`` header for a rewritten tool name, prompt name,
resource URI or response ID when the body was not changed, because the value was written with JSON
escapes or was not completely in the first data chunk. The end of the body was then taken as the
beginning of the next request on the same HTTP/1.1 upstream connection.
