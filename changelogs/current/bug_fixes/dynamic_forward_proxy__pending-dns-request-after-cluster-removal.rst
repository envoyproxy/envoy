Fixed a use-after-free in the dynamic forward proxy cluster when CDS removes the cluster while a
request waits for its asynchronous host selection. The request no longer releases its pending DNS
request slot into the cluster's DNS cache after the cache is destroyed.
