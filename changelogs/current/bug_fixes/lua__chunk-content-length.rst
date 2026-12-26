Fixed the Lua filter setting ``content-length`` to the length of a single chunk when a script calls
``setBytes()`` on a chunk from ``bodyChunks()``. The header is now removed if the length of the chunk changes,
and left alone otherwise.
