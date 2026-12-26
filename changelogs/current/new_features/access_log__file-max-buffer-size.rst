Added the :option:`--file-buffer-max-size-kb` command line option to bound the memory buffered for
each log file whose writes are blocked, e.g. a named pipe with a stalled reader. Once the buffered
data reaches the limit, further log entries are dropped and counted in the new
``filesystem.write_dropped`` :ref:`statistic <config_access_log_stats>`. If set, the limit must be
greater than :option:`--file-flush-min-size-kb`. The buffer is unbounded by default.
