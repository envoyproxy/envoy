Fixed the connection limit filter's active connection count underflowing when a connection that
the filter never counted was closed. This happened when a connection was accepted while the filter
was runtime disabled, or when an earlier read filter stopped iteration before the connection limit
filter ran. The underflowed count made the filter reject every new connection on the listener
until Envoy was restarted.
