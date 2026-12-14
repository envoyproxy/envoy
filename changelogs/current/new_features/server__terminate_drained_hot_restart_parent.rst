Added the :option:`--terminate-drained-parent` command line option, which terminates a drained TCP,
UDP proxy, or HTTP/3 hot restart parent before :option:`--parent-shutdown-time-s`. Termination
follows two consecutive drain status checks, at the stats flush interval, confirming that
connections, sessions, and pending forwarding have drained. Unsupported listeners and UDP filters
retain the existing shutdown timeout.
