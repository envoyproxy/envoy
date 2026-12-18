The ``starttls`` transport socket now refuses a switch to secure transport that is requested while
its clear-text socket is still writing, for example from a write buffer low watermark callback. The
switch used to destroy the clear-text socket while the write still used it. A refused switch
returns ``false`` and leaves the connection in clear text, and the caller can ask again once the
write has returned. A switch requested from inside a read is refused the same way.
