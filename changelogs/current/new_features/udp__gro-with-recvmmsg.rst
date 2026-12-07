Added default-false runtime guard ``envoy.reloadable_features.udp_gro_with_recvmmsg``. When
enabled on platforms supporting both UDP GRO and ``recvmmsg()``, UDP sockets configured with GRO
and ``recvmmsg()`` enabled read packets using ``recvmmsg()`` combined with GRO instead of
single-message ``recvmsg()`` with GRO.
