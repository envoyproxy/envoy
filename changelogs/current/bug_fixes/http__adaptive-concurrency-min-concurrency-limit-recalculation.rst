Fixed the adaptive concurrency filter's gradient controller recalculating the minRTT every 5 sample
windows while the concurrency limit was held at a ``min_concurrency_limit`` above
``min_concurrency``. Each recalculation dropped the limit to ``min_concurrency``, which cut
throughput under overload. Holding such a minimum now triggers at most one recalculation between two
periodic ones.
