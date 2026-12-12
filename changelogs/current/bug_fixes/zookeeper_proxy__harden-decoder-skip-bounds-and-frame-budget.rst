Fixed missing buffer and packet-length bounds checks in ZooKeeper decoder string skipping and
reset the per-packet length cursor before framing each packet header across reads and writes.
