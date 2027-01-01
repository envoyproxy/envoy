The HTTP/1 BalsaParser now frees its header buffer when a message completes instead of when the
next message starts. An idle keep-alive connection, or an upgraded one such as a WebSocket, no
longer holds the bytes of its last headers (one 4 KiB block or more per parser).
