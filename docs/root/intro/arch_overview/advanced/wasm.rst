.. _arch_overview_wasm:

Wasm
====

Envoy supports execution of Wasm plugins: the Wasm modules written against the `Proxy-Wasm specification
<https://github.com/proxy-wasm/spec>`_, which defines an extension interface through which the modules can implement
custom extension logic. Currently, the `Proxy-Wasm ABI (Application Binary Interface) version 0.2.1
<https://github.com/proxy-wasm/spec/tree/main/abi-versions/v0.2.1>`_ is recommended. Wasm offers a portable and compact
binary executable format that can be compiled once from a variety of languages (`C++
<https://github.com/proxy-wasm/proxy-wasm-cpp-sdk>`_, `Rust <https://github.com/proxy-wasm/proxy-wasm-rust-sdk>`_) and
run anywhere. Please see the :ref:`sandbox example <install_sandboxes_wasm_filter>` for instructions on how to create
and deploy a Wasm module.

Envoy provides several extension points at which Wasm plugins can be invoked:

* As an :ref:`HTTP filter <envoy_v3_api_msg_extensions.filters.http.wasm.v3.Wasm>`
* As a :ref:`network-level (L4) filter <envoy_v3_api_msg_extensions.filters.network.wasm.v3.Wasm>`
* As a :ref:`StatsSink <envoy_v3_api_msg_extensions.stat_sinks.wasm.v3.Wasm>`
* As an :ref:`AccessLogger <envoy_v3_api_msg_extensions.access_loggers.wasm.v3.WasmAccessLog>`
* As a :ref:`background service <envoy_v3_api_msg_extensions.wasm.v3.WasmService>`

The particular functions that Envoy invokes on a Wasm plugin depend on the extension point at which it is configured.

Contexts, plugins, and VMs
--------------------------

A Wasm context refers to the interface implementation between the host (Envoy) and the guest (Wasm bytecode). For an
HTTP filter, there are two types of contexts: a *root context* (context with ID 0) represents the configuration-only
context, and a *per-request context* that is created once per each request.

A Wasm VM refers to the execution instance of a Wasm bytecode module. Multiple VMs can be created for the same bytecode
when using the ``vm_id`` field, and they each would have separate per-VM memory. The opposite is also true, the same VM
can contain multiple implementations for different extensions (plugins), to be used in different contexts. VM sharing
optimizes the runtime overhead and reduces the total binary size of the bytecode since the extensions can share the
code.

A Wasm plugin is the link between the context and the VM. It identifies which Wasm VM to use for a context, which
extension to invoke within the Wasm VM execution instance (via the :ref:`root_id
<envoy_v3_api_field_extensions.wasm.v3.PluginConfig.root_id>` field value), and how to route the configuration call to
the extension during the xDS update.


Execution model for filters
---------------------------

At runtime, the Wasm modules are executed inline in the worker threads via a series of stream callbacks as defined by
the ABI. The worker threads operate independently and do not share the Wasm execution instances and their runtime
memory. Asynchronous or blocking operations are delegated to Envoy to perform; upon completion, Envoy then invokes a
separate completion callback on the plugin.

At configuration time, the Wasm modules are loaded into the Wasm engine on the main thread. A separate Wasm execution
instance is spawned for each combination of the module binary and the :ref:`vm_id
<envoy_v3_api_field_extensions.wasm.v3.VmConfig.vm_id>` field value. The instance receives the Wasm configuration for
each plugin via a callback, possibly repeatedly for each xDS listener encapsulating the Wasm filter. If the callback
accepts the configuration, the main execution instance is cloned to each worker thread.

Note that this configuration model is distinct for the Wasm filter. Unlike a regular HTTP filter that is instantiated
independently for each xDS listener, xDS listeners share the same main Wasm execution instance across xDS updates.

Envoy Attributes
----------------

Wasm ABI exposes Envoy-specific host attributes via the dedicated `proxy_get_property
<https://github.com/proxy-wasm/spec/tree/main/abi-versions/v0.2.1#proxy_get_property>`_ interface stub. These are the
standard :ref:`attributes <arch_overview_attributes>` and the values are returned via the type-specific binary
serialization.

.. _arch_overview_wasm_foreign_functions:

Foreign functions
-----------------

Envoy offers additional functionality over the Proxy-Wasm ABI via `proxy_call_foreign_function
<https://github.com/proxy-wasm/spec/tree/main/abi-versions/v0.2.1#proxy_call_foreign_function>`_ binary interface:

* ``sign`` creates cryptographic signatures.
* ``verify_signature`` verifies cryptographic signatures.
* ``compress`` applies ``zlib`` compression.
* ``uncompress`` applies ``zlib`` decompression.
* ``declare_property`` creates a placeholder filter state object with the type information.
* ``set_envoy_filter_state`` set a filter state object.
* ``clear_route_cache`` updates the selected route.
* ``expr_create`` compiles a CEL expression for evaluation.
* ``expr_evalute`` evaluates a compiled CEL expression.
* ``expr_delete`` deletes a compiled CEL expression.
* ``redis_call`` issues a Redis command against a cluster that speaks RESP2 (directly, or via an
  ``envoy_internal`` address naming an internal listener), e.g. a :ref:`Redis proxy
  <config_network_filters_redis_proxy>` network filter. See :ref:`Redis calls
  <arch_overview_wasm_redis_call>` below for the full argument/result wire format.

.. _arch_overview_wasm_redis_call:

Redis calls
~~~~~~~~~~~

The ``redis_call`` foreign function lets a plugin issue a Redis command without speaking RESP2
framing or managing connections itself. Envoy acquires a connection from a generic
:ref:`Tcp::ConnectionPool <arch_overview_conn_pool>` for the target cluster, writes the command
using the same RESP2 encoder/decoder as the :ref:`Redis proxy
<config_network_filters_redis_proxy>` network filter, and releases the connection back to the pool
once the single reply has been read. It is deliberately thin: no key-based shard hashing, Redis
Cluster MOVED/ASK redirection, or pipelining -- one request and one reply per call.

The call is split into two parts, the same split as every other asynchronous foreign function:

1. The foreign function call itself is synchronous and only starts the Redis request; it returns
   immediately with either an error, or a ``call_id`` identifying the eventual result.
2. The result is delivered later, asynchronously, via the same Envoy-specific host-to-guest
   callback ``envoy_on_redis_call_result`` **on the context that issued the call**. ``onRedisCallResult`` is available on
   both root and stream-level contexts, so a module issuing ``redis_call`` from a stream-level
   context receives its result there directly, with no need to route it back itself.

Both the argument and result payloads are Protobuf messages
(``envoy.source.extensions.common.wasm.RedisCallArguments`` / ``RedisCallStartResult`` /
``RedisCallResult``), serialized the same way as every other foreign function argument/result.
These protos live under ``source/`` rather than in a published API or SDK package, so a module
must bundle its own copy of (or hand-decode) the wire format described below.

**Supported commands**

``redis_call`` is a denylist, not an allowlist. The denylist exists because the connection is
released back to the pool after one reply, so a command that mutates per-connection state, or that
can produce more than one reply, could leak onto an unrelated later call that reuses the same
connection. It is **not** a privilege boundary -- destructive/administrative commands like
``FLUSHALL`` are not denylisted, since a Wasm module is operator-configured. Rejected by command
name (case-insensitively), before any connection is acquired:

* ``AUTH``, ``HELLO``, ``SELECT``, ``RESET`` -- change per-connection auth/protocol/DB state.
* ``MULTI``, ``EXEC``, ``DISCARD``, ``WATCH``, ``UNWATCH`` -- transaction state is per-connection
  and can't span a ``redis_call``'s single round trip.
* ``SUBSCRIBE``/``UNSUBSCRIBE`` (and variants), ``MONITOR`` -- produce an unbounded stream of
  pushed replies.
* ``QUIT`` -- closes the connection after its reply, which would look like a normal call while
  releasing a dead connection back to the pool.
* ``CLIENT`` -- rejected wholesale, since subcommands like ``TRACKING``/``REPLY``/``PAUSE`` mutate
  per-connection state.
* ``READONLY``, ``READWRITE``, ``ASKING`` -- alter per-connection cluster-routing mode.
* ``SYNC``, ``PSYNC``, ``REPLCONF`` -- enter unbounded replication streaming.

Blocking commands (``BLPOP``, ``BRPOP``, ``WAIT``, etc.) are **not** denylisted, but tie up a
pooled connection for however long they block, up to ``timeout_millis`` below.

**Request** (``RedisCallArguments``):

``cluster``
  Name of the cluster to send the command to. Must resolve to something that speaks RESP2 on its
  downstream-facing side -- directly, or via an ``envoy_internal`` address naming an internal
  listener (e.g. a :ref:`Redis proxy <config_network_filters_redis_proxy>` network filter).
  ``redis_call`` does not implement its own cluster-aware host/shard selection, auth, or
  redirection handling.

``command_args``
  The Redis command and its arguments, e.g. ``["GET", "mykey"]``. Must be non-empty and not name a
  denylisted command. No size cap beyond the calling module's own linear memory.

``timeout_millis``
  Mandatory, bounded to 5 minutes. Destroying the originating context cancels the call
  silently, with no result delivered to the guest. ``timeout_millis`` otherwise bounds how long
  the call may run.

There is no dedicated concurrency limit on outstanding calls: backpressure comes from the target
cluster's own circuit breakers, the same as ``httpCall``/``grpcCall``.

The foreign function call returns:

* ``WasmResult::Ok`` with a serialized ``RedisCallStartResult`` on success.
* ``WasmResult::BadArgument`` if ``command_args`` is empty or rejected, ``timeout_millis`` is zero
  or exceeds 5 minutes, the cluster doesn't exist/has no connection pool, or the call is made from
  the VM context (outside any root or stream context).
* ``WasmResult::Unimplemented`` if the module doesn't export ``envoy_on_redis_call_result``, so the
  command is rejected up front instead of being sent upstream with nowhere for the reply to go.

**Start result** (``RedisCallStartResult``), returned synchronously:

``call_id``
  Identifies this call's eventual ``RedisCallResult``, delivered via ``onRedisCallResult`` on the
  context that issued the call. Unique among calls currently outstanding on that context, but not
  globally -- a module tracking state across multiple contexts must key on both.

**Result** (``RedisCallResult``), delivered via ``onRedisCallResult(call_id, data_size)``:

``status``
  ``Ok`` or ``Failure``. Failure covers connection/pool errors, a reply whose first byte isn't a
  valid RESP2/RESP3 type byte -- rejected outright rather than accepted via the decoder's
  request-side inline-command fallback, since this client only ever expects a reply here -- a
  timeout, and a reply exceeding the 10 MiB re-encoded-size cap -- enforced cumulatively against
  wire bytes received, not only once a reply finishes decoding. That cap bounds wire bytes, not the RESP decoder's own transient
  allocation while decoding an aggregate's header, which the decoder bounds separately via its own
  element-count/nesting limits. An unsolicited second reply arriving on the same connection after
  the first has already been delivered does not change that already-delivered result; it only
  causes the connection to be closed rather than released back to the pool.

``response``
  On ``Ok``, the reply re-encoded as RESP2 regardless of whether the peer spoke RESP2 or RESP3.
  RESP2's null array and null bulk string forms aren't distinguished internally, so a null reply is
  always re-encoded as the null bulk string (``$-1\r\n``). Empty on ``Failure``.

``call_id``
  Matches the ``call_id`` from this call's ``RedisCallStartResult``.

A plugin using ``redis_call`` implements ``onRedisCallResult`` -- declared on
``EnvoyContextBase``, and so available on both ``EnvoyRootContext`` and ``EnvoyContext`` (see
``source/extensions/common/wasm/ext/envoy_proxy_wasm_api.h``) -- on whichever context issues the
call. For the C++ SDK, a stream-level context class issuing (or receiving the result of) a
``redis_call`` must derive from ``EnvoyContext``, not a bare ``proxy_wasm::Context``: the
host-to-guest trampoline that delivers the result (``envoy_on_redis_call_result`` in
``wasm_vm.cc``, used by the Null VM runtime) unconditionally ``static_cast``s a non-root context to
``EnvoyContext*`` before calling ``onRedisCallResult`` on it. A minimal, correct implementation
(C++ SDK):

.. code-block:: c++

  void MyFilterContext::onRedisCallResult(uint32_t call_id, uint32_t data_size) {
    auto data = getBufferBytes(WasmBufferType::CallData, 0, data_size);
    RedisCallResult result;
    if (!result.ParseFromString(data->toString())) {
      return;
    }
    // call_id matches the id returned by the redis_call this result belongs to; a module issuing
    // more than one concurrent call on this context must track its own per-call_id state to know
    // which one this is.
    onMyRedisCallResult(call_id, result);
  }

``onMyRedisCallResult`` is plugin-specific: it's whatever the context needs to do with the result
(resume a paused request, write a header, etc.). Because delivery is always to the issuing context
itself, a module never needs to route a result back to a different context the way DNS
resolution's root-only ``onResolveDns`` requires.

A call still outstanding when its context is destroyed -- including when reconfiguration replaces
a root context, or a stream ends before its ``redis_call`` completes -- is cancelled silently, the
same way ``httpCall``/``grpcCall`` cancel their own outstanding requests on context destruction. No
result is delivered to the guest for it; a module that needs to know its call never completed must
track that itself (e.g. by also acting on the context's own destruction/stream-end callback).

Wasm runtime
------------

Envoy Wasm can be :ref:`configured <envoy_v3_api_field_extensions.wasm.v3.VmConfig.runtime>` to use one of several Wasm
runtime implementations: ``V8``, ``WAMR``, or ``Wasmtime``, as long as the runtime is included in the Envoy
distribution.  There is also a special pseudo-Wasm runtime, called the "Null VM", in which Wasm plugin code is compiled
to native (non-Wasm) code and statically linked directly into the Envoy binary.

