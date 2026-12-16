Fixed the reverse tunnel responder's idle ping read taking at most one ``RPING`` response per read
event and dropping a response split across reads. A split response counted as a miss, and of two
responses that arrived together the second stayed unread until the next one arrived. The read now
takes every whole response it gets and keeps the start of a split one for the next read. A read
that finds nothing, as when an earlier read took the bytes an event announced, no longer closes the
tunnel as a read error.
