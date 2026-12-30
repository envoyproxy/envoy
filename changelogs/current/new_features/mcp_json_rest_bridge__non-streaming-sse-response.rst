Added Server-Sent Events (SSE) response transcoding support for non-streaming ``tools/call`` responses when the
upstream returns ``text/event-stream``, wrapping each complete SSE event payload as a text content item in the
JSON-RPC ``content`` array.
