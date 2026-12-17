The downstream reverse-tunnel initiator (``envoy.bootstrap.reverse_tunnel.downstream_socket_interface``)
now generates a per-connection UUID as each tunnel's correlation key instead of using the outbound
socket's local address, advertises that UUID in the ``x-envoy-reverse-tunnel-connection-id``
handshake header (replacing the numeric Envoy connection ID), and propagates it into accepted
``rc://`` listener connections via ``IoHandle::mergeStateInto`` under the
``envoy.reverse_tunnel.initiator_connection_id`` filter-state key. Premature connection closes
before handshake completion now also increment the ``connection_close`` handshake failure counter.
