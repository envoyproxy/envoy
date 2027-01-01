The upstream reverse tunnel socket interface's idle ping read now takes every whole ``RPING``
response a read returns and keeps the start of one split across reads for the next read. Before, it
took at most one response per read event, so of two responses that arrived together the second
stayed unread until the next one arrived, and it dropped a read shorter than five bytes, so a split
response counted as a miss. A short read that is not the start of ``RPING`` now counts as a miss
too. A read that finds nothing, as when an earlier read took the bytes an event announced, no
longer closes the tunnel as a read error.
