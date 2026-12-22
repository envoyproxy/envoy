Fixed a use-after-return in the composite and aggregate clusters when a sub-cluster selects its
host asynchronously, such as a dynamic forward proxy cluster on a DNS cache miss. The context the
parent passed to the sub-cluster now lives until the selection completes or is cancelled, and the
aggregate cluster now forwards the asynchronous result to the request instead of dropping it.
