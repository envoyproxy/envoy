Fixed a request that hung on a new reverse tunnel when the initiator read it together with the
handshake response. The initiator kept those bytes, but did not read them until the responder sent
more data on the tunnel.
