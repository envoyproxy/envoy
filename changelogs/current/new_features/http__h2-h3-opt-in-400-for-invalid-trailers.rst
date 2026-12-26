HTTP/2 and HTTP/3 reset the stream by default when UHV rejects request trailers.
Enable ``envoy.reloadable_features.http2_h3_send_400_for_invalid_trailers`` to send
a 400 Bad Request response on the affected stream. If Envoy has already sent final
response headers, it resets the stream.
