Fixed a crash of the ``cache`` filter when the cache fails to read the body of an entry, for example
because of an error of the disk that is used by the file system cache. The filter resets the stream
now.
