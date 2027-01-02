Fixed the ``file_server`` HTTP filter so that it stops reading at the end of the file. If a file was
truncated while the filter was sending it, the filter read from the file in an endless loop. It now
resets the stream. If the last chunk of the file filled the write buffer of the downstream stream,
the filter sent the end of the stream a second time after the buffer was drained.
