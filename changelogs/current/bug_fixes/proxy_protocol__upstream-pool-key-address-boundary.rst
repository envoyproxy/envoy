Fixed the :ref:`upstream proxy protocol transport socket
<extension_envoy.transport_sockets.upstream_proxy_protocol>` giving two different source and
destination address pairs the same connection pool when their addresses, joined as strings, read the
same, for example ``1.2.3.4:5`` to ``67.8.9.1:80`` and ``1.2.3.4:56`` to ``7.8.9.1:80``. Upstream
connections made for the second pair carried the first pair's addresses and TLVs in their PROXY
protocol header.
