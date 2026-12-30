Fixed the Go dynamic module SDK to release the data an HTTP filter stored with ``SetData`` when the
filter is destroyed, including the data stored in ``OnStreamComplete`` or ``OnDestroy``. An upstream
filter, which gets no stream complete call, kept that data for the life of the module, and now
releases it when its upstream request ends, after which ``GetData`` on the downstream stream returns
nil for its keys.
