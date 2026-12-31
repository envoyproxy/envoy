Fixed the dynamic modules listener filter ``close_socket`` callback closing a socket that was
already closed, which failed an assertion in debug builds. The callback now does nothing when the
socket is closed, so the termination details of the first close are kept.
