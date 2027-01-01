Fixed stats eviction dropping histogram values recorded between a flush's merge and its eviction
pass. Those values now reach stat sinks on the next flush.
