.. _arch_overview_http3_listener_generation:

HTTP/3 across hot restarts and listener updates
===============================================

The :ref:`listener generation connection ID generator
<envoy_v3_api_msg_extensions.quic.connection_id_generator.listener_generation.v3.Config>` keeps QUIC
connections on the listener that accepted them across :ref:`hot restarts
<arch_overview_hot_restart>` and listener updates, within the limitations below. New connections go
to the published generation.

Compared with the :ref:`default behavior <arch_overview_http3_downstream_hot_restart>`:

* A hot restart child receives the packets of its connections directly, not forwarded by the parent.
* The number of workers (:option:`--concurrency`) can change across a hot restart.
* A listener update that replaces the listener keeps the connections of the old listener. This
  includes updates that add or remove addresses, or that use only ``default_filter_chain``.
* A new listener can use the address of a listener that is still draining.

Every generation opens one ``SO_REUSEPORT`` socket per worker on the listener's address, and an eBPF
program picks which of these sockets receives each packet.

.. note::

  This generator requires:

  * Linux with ``CAP_BPF``.
  * :ref:`bpffs_pin_dir
    <envoy_v3_api_field_extensions.quic.connection_id_generator.listener_generation.v3.Config.bpffs_pin_dir>`
    on a mounted BPF file system, such as the default ``/sys/fs/bpf/envoy`` on ``/sys/fs/bpf``.
    Envoy creates the directory and needs write access to it, which ``CAP_BPF`` doesn't grant.
  * The ``envoy.restart_features.defer_worker_routing_init`` runtime guard enabled.
  * :ref:`enable_reuse_port <envoy_v3_api_field_config.listener.v3.Listener.enable_reuse_port>` set
    to true on the listener.

Generations
-----------

Every listener version that has its own sockets is a *generation*. Each hot restart instance and
each listener update that isn't applied in place starts a new generation. An in place update keeps
both the sockets and the generation.

The program and its maps are pinned in a directory shared by the Envoy instances with the same base
ID serving an address:

.. code-block:: text

  <bpffs_pin_dir>/<base ID>/net:[<network namespace inode>]/<address>

The base ID is the one in effect: set by :option:`--base-id`, picked by
:option:`--use-dynamic-base-id`, or 0 with :option:`--disable-hot-restart`. The network namespace
is written like the target of ``/proc/self/ns/net``. Dots in the address are replaced by
underscores. For example, an instance with base ID 0 that serves ``127.0.0.1:443`` and ``[::]:443``
in the initial network namespace and runs two generations uses:

.. code-block:: text

  /sys/fs/bpf/envoy/0/net:[4026531840]/127_0_0_1:443/
    cid_key
    generation_1
    generation_2
    generations
    prog
    routing
  /sys/fs/bpf/envoy/0/net:[4026531840]/[::]:443/
    ...

* ``prog`` is the routing program.
* ``generation_<N>`` holds the open sockets of the workers of generation ``N``, indexed by worker.
* ``generations`` maps each generation to the sockets of its workers.
* ``routing`` holds the *published* generation, which receives new connections, and its number of
  workers.
* ``cid_key`` holds the random key that masks the generation and worker index in connection IDs, so
  that observers can't link the connection IDs of one connection (RFC 9000 section 5.1). It is
  written with the pins and kept while they exist.

The pins outlive the Envoy instances, until the BPF file system is unmounted or the directory is
removed, which is safe while no instance serves the address. A later instance adopts them, including
the connection ID key, if the pinned routing program has the same version and masking as its own.

A new listener claims the first generation after the published one whose sockets are all closed.
The claim is made under a lock on the pin directory.

New connections move to a new generation, on all workers at once, at these points:

* Hot restart: once the child's listeners are warmed and its workers started. Until then the parent
  keeps accepting and serving new connections. The parent is told to stop accepting only after the
  switch.
* Listener update: once the new listener is :ref:`warmed <config_listeners_lds>`. Until then the
  listener it replaces keeps accepting and serving new connections. It stops accepting only after
  the switch.
* In place listener update: never, the generation doesn't change.
* Start while no generation of the address has open sockets: immediately. The connections wait in
  the sockets until the listener is warmed and the workers start.

Pinned files
------------

Envoy doesn't remove an address's directory when it stops serving the address. Each
``generation_<N>`` and ``generations`` takes about 2 KiB of kernel memory, ``routing`` and
``cid_key`` less than 1 KiB each, and ``prog`` its JIT-compiled image, shown by
``bpftool prog show``. Generation numbers wrap around after 255, and a
closed generation's pin stays until its number is claimed again, so an address accumulates up to
256 of them, about 512 KiB.

While no instance serves the address, delete its directory to:

* Rotate the connection ID key, which is otherwise kept across full restarts.
* Free the memory of addresses, base IDs and network namespaces that are no longer served.
* Remove ``<address>_tmp_<pid>`` and ``<address>_unpin_<pid>`` directories left by an instance that
  exited while pinning or unpinning.

Deleting it while an instance serves the address makes the next listener attach a new routing
program to the address's sockets, which misroutes the running instances' connections.

Connection IDs
--------------

Every connection ID that Envoy issues is 10 bytes long. With ``h`` being the SipHash-1-3 of bytes
0-7 under the key in ``cid_key``, the bytes are:

+-------+--------------------------------------------------+
| Bytes | Content                                          |
+=======+==================================================+
| 0-7   | SipHash of a counter under a secret random key.  |
+-------+--------------------------------------------------+
| 8     | The generation masked with bits 8-15 of ``h``.   |
+-------+--------------------------------------------------+
| 9     | The worker index masked with bits 0-7 of ``h``.  |
+-------+--------------------------------------------------+

With :ref:`unmasked_connection_ids
<envoy_v3_api_field_extensions.quic.connection_id_generator.listener_generation.v3.Config.unmasked_connection_ids>`
bytes 8 and 9 hold the generation and worker index as they are. The routing program then computes no
hash, at the cost of observers linking connection IDs to the instance and worker.

Routing
-------

The program applies the first rule that matches a packet. Packet types are those of RFC 9000:
short header packets (section 17.3.1), and long header packets, including Initial (section 17.2.2),
0-RTT (section 17.2.3) and Handshake (section 17.2.4) packets. Handshake packets are recognized for
QUIC versions 1 and 2 (RFC 9369 section 3.2).

+----------------------------------------+--------------------------------------------------------+
| Packet                                 | Selected socket                                        |
+========================================+========================================================+
| UDP payload shorter than 16 bytes, too | Any socket, picked by the kernel.                      |
| short to be a QUIC packet (RFC 9000    |                                                        |
| section 10.3)                          |                                                        |
+----------------------------------------+--------------------------------------------------------+
| Short header packet                    | The socket of the connection ID's worker. If it        |
|                                        | doesn't exist, any socket, picked by the kernel.       |
+----------------------------------------+--------------------------------------------------------+
| Handshake packet with a 10 byte        | That socket.                                           |
| connection ID whose worker's socket    |                                                        |
| exists                                 |                                                        |
+----------------------------------------+--------------------------------------------------------+
| Long header packet with a connection   | If a generation is published, a worker of it, picked   |
| ID of at least 8 bytes                 | by the kernel's hash of the packet's addresses and     |
|                                        | ports. Otherwise, or if that worker's socket doesn't   |
|                                        | exist, any socket, picked by the kernel.               |
+----------------------------------------+--------------------------------------------------------+
| Any other packet                       | Any socket, picked by the kernel.                      |
+----------------------------------------+--------------------------------------------------------+

Limitations
-----------

* At most 256 workers. With more, listeners using the generator fail to load.
* At most 256 generations with open sockets per address. Further listeners on it fail to load. A
  hot restart child whose listener fails this way still takes over, without a listener until a
  later update loads it.
* Initial and 0-RTT packets of a handshake started before a publish go to the new generation and
  are lost: Initial packets are resent after a probe timeout (RFC 9002 section 6.2), 0-RTT data
  after the handshake (RFC 9000 section 13.3), and a client hello spanning several packets fails.
  A client address change during the handshake has the same effect.
* A datagram is routed by its first packet, so a Handshake packet coalesced behind an Initial packet
  (RFC 9000 section 12.2) is routed as an Initial. Such a datagram of a handshake started before a
  publish is lost, and the client resends the Handshake packet alone, without its discarded Initial
  keys (RFC 9001 section 4.9.1), after a probe timeout.
* With :ref:`prefer_gro <envoy_v3_api_field_config.core.v3.UdpSocketConfig.prefer_gro>`, the
  kernel merges consecutive datagrams from one client address and port and routes them by the first
  one. Packets of another connection from the same address and port can reach the wrong generation,
  which answers with a stateless reset (RFC 9000 section 10.3).
* If the published instance exits, for example a crashed hot restart child, the remaining draining
  listeners drop new connections until another listener publishes.
* A listener fails to load if the address's pinned routing program has a different version and a
  generation with open sockets, for example after a hot restart into such a build. A full restart is
  needed, which also replaces the connection ID key.
* Changing a listener's connection ID generator or its :ref:`bpffs_pin_dir
  <envoy_v3_api_field_extensions.quic.connection_id_generator.listener_generation.v3.Config.bpffs_pin_dir>`,
  through a listener update or a hot restart, isn't supported.

Rationale
---------

* Without this generator, a hot restart child reads nothing until the parent drains, the parent
  forwards the child's packets through both main threads, and both must run the same number of
  workers. A listener update gives the new listener the old listener's sockets, and the old listener
  keeps reading them while draining, so either can receive the other's packets. Separate sockets
  per generation avoid both.
* Short header packets identify their connection only by its connection ID (RFC 9000 section 17.3.1),
  so the connection ID carries the generation and worker.
* Both are masked so that observers can't link the connection IDs of a connection (RFC 9000 section 5.1).
* A client's first connection ID is random (RFC 9000 section 7.2) and may decode to any generation,
  so long header packets go to the published generation. Later Initial packets carry Envoy's
  connection ID but can't be told apart from the first, hence the handshake limitation.
* Handshake packets always carry Envoy's connection ID (RFC 9000 section 7.2), so they are routed by it.
