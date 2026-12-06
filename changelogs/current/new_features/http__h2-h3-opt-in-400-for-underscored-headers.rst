When UHV rejects an initial request header because its name contains an underscore, HTTP/2
and HTTP/3 reset the affected stream by default. Enable
``envoy.reloadable_features.http2_h3_send_400_for_underscored_headers`` to send a 400 Bad
Request response on that stream, matching HTTP/1.
