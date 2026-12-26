Fixed two use-after-free bugs in the ``redis_proxy`` network filter. Cancelling a command delayed by
a delay fault, for example when the downstream connection closed, did not cancel the upstream
request it wrapped, so the upstream response was delivered to the freed request. And the
``cluster``, ``randomkey`` and ``info.shard`` commands and the commands sent to all shards (such as
``config``, ``info`` or ``keys``) returned a request handle even when they had already replied
because no upstream host was available, so the filter stored that handle in its already freed
pending request. Such commands no longer return a handle, and cancelling a delayed command now
cancels its upstream request.
