.. _arch_overview_hot_restart:

Hot restart
===========

Ease of operation is one of the primary goals of Envoy. In addition to robust statistics and a local
administration interface, Envoy has the ability to “hot” or “live” restart itself. This means that
Envoy can fully reload itself (both code and configuration) without dropping existing connections
during the :ref:`drain process <arch_overview_draining>`. However, existing connections are not
transferred to the new Envoy process: they must complete during the drain process or be terminated.
The hot restart functionality has the following general architecture:

* The two active processes communicate with each other over unix domain sockets using a basic RPC
  protocol. All counters are sent from the old process to the new process over the unix domain, and
  gauges are transported except those marked with ``NeverImport``. After hot restart is finished, the
  gauges transported from the old process will be cleanup, but special gauge like
  :ref:`server.hot_restart_generation statistic <server_statistics>` is retained.
* The new process fully initializes itself (loads the configuration, does an initial service
  discovery and health checking phase, etc.) before it asks for copies of the listen sockets from
  the old process. The new process starts listening and then tells the old process to start
  draining.
* During the draining phase, the old process attempts to gracefully close existing connections. How
  this is done depends on the configured filters. The drain time is configurable via the
  :option:`--drain-time-s` option and as more time passes draining becomes more aggressive.
* Later, usually after the drain sequence, the new Envoy process tells the old Envoy process to shut
  itself down. This time is configurable via the :option:`--parent-shutdown-time-s` option. Note
  that the `--parent-shutdown-time-s` option is independent of the `--drain-time-s` value, and so
  the parent shutdown time should be set to a larger value.
  The experimental runtime guard
  ``envoy.reloadable_features.hot_restart_terminate_drained_parent`` (disabled by default)
  allows earlier termination of drained TCP, UDP proxy, and HTTP/3 parents. TCP listening sockets
  must be closed, and connections, UDP sessions, QUIC time-wait state, and pending writes must drain.
  UDP drain state is checked every 100 milliseconds. Through the existing stats exchange, the child
  takes over UDP sockets before the parent stops reading them and finishes forwarding; termination
  follows a later stats response. UDP requires the guard in both processes, and raw UDP also requires
  ``envoy.reloadable_features.udp_hot_restart_session_handoff``. Disabling parent stats merging
  disables early termination. Internal listeners, restored-destination handoff, UDP filters without
  drain readiness, and older parent binaries retain the configured shutdown timeout.
* Any remaining connections to the old Envoy process are closed. The hot restart functionality
  does not transfer existing connections to the new process.
* Envoy’s hot restart support was designed so that it will work correctly even if the new Envoy
  process and the old Envoy process are running inside different containers. Communication between
  the processes takes place only using unix domain sockets.
* An example restarter/parent process written in Python is included in the source distribution at
  :repo:`restarter/hot-restarter.py <restarter/hot-restarter.py>`.
  This parent process is usable with standard process control utilities such as monit/runit/etc.

Envoy's default command line options assume that only a single set of Envoy processes is running on
a given host: an active Envoy server process and, potentially, a draining Envoy server process that
will exit as described above. The :option:`--base-id` or :option:`--use-dynamic-base-id` options
may be used to allow multiple, distinctly configured Envoys to run on the same host and hot restart
independently.

.. note::

 Currently, updating a listener's :ref:`socket_options <envoy_v3_api_field_config.listener.v3.Listener.socket_options>` during a hot restart isn't supported.
 The old process socket options will be used. A bound socket also keeps its ``IPV6_V6ONLY`` mode, so for an IPv6 TCP
 listener on ``::`` whose :ref:`ipv4_compat <envoy_v3_api_field_config.core.v3.SocketAddress.ipv4_compat>` differs from
 the mode of the parent's socket, when both the listener and the parent's socket use reuse port, the new process opens its
 own sockets, and connections still queued on the parent's sockets when it closes them are reset. Otherwise it uses the
 parent's sockets and logs a warning, and the mode changes only once Envoy opens new sockets for the address.
 Setting the runtime guard ``envoy.reloadable_features.listener_socket_reuse_compares_v6only`` to ``false`` keeps the
 parent's sockets as before.
 If it is required to update socket options either do a full restart or perform an LDS based listener update.
 For HTTP/3 listeners, an LDS based listener update may drop traffic, see :ref:`HTTP/3 hot restarts and listener updates
 <arch_overview_http3_downstream_hot_restart>`.

.. note::

 This feature is not supported on Windows.

Socket handling
---------------

By default, Envoy uses :ref:`reuse_port
<envoy_v3_api_field_config.listener.v3.Listener.enable_reuse_port>` sockets on Linux for better
performance. This feature works correctly during hot restart because Envoy passes each socket
to the new process by worker index. Thus, no connections are dropped in the accept queues of
the draining process, except when the new process opens its own sockets for a changed
``ipv4_compat`` as the note above says.

.. attention::

  In the uncommon case in which concurrency changes during hot restart, no connections will be
  dropped if concurrency increases. However, if concurrency decreases some connections may be
  dropped in the accept queues of the old process workers.
