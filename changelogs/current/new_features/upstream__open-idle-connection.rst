Added ``Http::ConnectionPool::Instance::openIdleConnection()`` and its ``HttpPoolData::openIdleConnection()``
passthrough, which let an extension open exactly one idle connection on an HTTP/2 connection pool whatever its
load, with the connection circuit breakers applied even to an empty pool.
