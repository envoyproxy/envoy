Fixed the :ref:`PROXY protocol listener filter <config_listener_filters_proxy_protocol>` so that the
size of its buffer depends on the data that was received and not on the length that is declared in
the PROXY protocol v2 header. Previously a connection could reserve 64KiB by sending 28 bytes.
