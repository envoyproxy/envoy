.. _arch_overview_dynamic_modules:

Dynamic modules
===============

Envoy has support for loading shared libraries at runtime to extend its functionality. In Envoy, these are known as "dynamic modules." More specifically, dynamic modules are shared libraries that implement the
:repo:`ABI <source/extensions/dynamic_modules/abi/abi.h>` written in a pure C header file. The ABI defines a set of functions
that the dynamic module must implement to be loaded by Envoy. Also, it specifies the functions implemented by Envoy
that the dynamic module can call to interact with Envoy.

Implementing the ABI from scratch requires an extensive understanding of the Envoy internals. For users, we provide an
official SDK that abstracts these details and provides a high-level API to implement dynamic modules. The SDK is currently
available in C++, Go, and Rust. In theory, any language that can produce a shared library can be used to implement dynamic modules.
Future development may include support for other languages.

Currently, dynamic modules are supported at the following extension points:

* As a :ref:`bootstrap extension <envoy_v3_api_msg_extensions.bootstrap.dynamic_modules.v3.DynamicModuleBootstrapExtension>`
  (:ref:`configuration <config_bootstrap_extensions_dynamic_modules>`).
* As a :ref:`cluster <envoy_v3_api_msg_extensions.clusters.dynamic_modules.v3.ClusterConfig>`.
* As an :ref:`xDS config validator <envoy_v3_api_msg_extensions.config.validators.dynamic_modules.v3.DynamicModuleConfigValidator>`.
* As a :ref:`listener filter <envoy_v3_api_msg_extensions.filters.listener.dynamic_modules.v3.DynamicModuleListenerFilter>`.
* As a :ref:`UDP listener filter <envoy_v3_api_msg_extensions.filters.udp.dynamic_modules.v3.DynamicModuleUdpListenerFilter>`
  (:ref:`configuration <config_udp_listener_filters_dynamic_modules>`).
* As an :ref:`access logger <envoy_v3_api_msg_extensions.access_loggers.dynamic_modules.v3.DynamicModuleAccessLog>`
  (:ref:`configuration <config_access_log_dynamic_modules>`).
* As a :ref:`formatter <envoy_v3_api_msg_extensions.formatter.dynamic_modules.v3.DynamicModuleFormatter>`.
* As a :ref:`stats sink <envoy_v3_api_msg_extensions.stat_sinks.dynamic_modules.v3.DynamicModuleStatsSink>`
  (:ref:`configuration <config_stat_sinks_dynamic_modules>`).
* As a :ref:`resource monitor <envoy_v3_api_msg_extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor>`
  (:ref:`configuration <config_overload_manager_dynamic_modules>`).
* As the :ref:`default socket interface <envoy_v3_api_msg_extensions.network.socket_interface.dynamic_modules.v3.DynamicModuleSocketInterface>`,
  which creates the sockets of every listener and cluster except the admin listener's.
* As a :ref:`network filter <envoy_v3_api_msg_extensions.filters.network.dynamic_modules.v3.DynamicModuleNetworkFilter>`.
* As an :ref:`HTTP filter <envoy_v3_api_msg_extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter>`.
* As an :ref:`HTTP early header mutation <envoy_v3_api_msg_extensions.http.early_header_mutation.dynamic_modules.v3.DynamicModuleEarlyHeaderMutation>`.
* As an :ref:`HTTP/1 header formatter <envoy_v3_api_msg_extensions.http.header_formatters.dynamic_modules.v3.DynamicModuleHeaderFormatter>`.
* As an :ref:`HTTP matching data input <envoy_v3_api_msg_extensions.matching.http.dynamic_modules.v3.HttpDynamicModuleMatchInput>`.
* As an :ref:`input matcher <envoy_v3_api_msg_extensions.matching.input_matchers.dynamic_modules.v3.DynamicModuleMatcher>`.
* As a :ref:`TLS certificate selector <envoy_v3_api_msg_extensions.transport_sockets.tls.cert_selectors.dynamic_modules.v3.DynamicModuleTlsCertificateSelector>`
  (:ref:`configuration <config_tls_certificate_selectors_dynamic_modules>`).
* As a :ref:`TLS certificate validator <envoy_v3_api_msg_extensions.transport_sockets.tls.cert_validator.dynamic_modules.v3.DynamicModuleCertValidatorConfig>`.
* As a :ref:`TLS handshaker <envoy_v3_api_msg_extensions.transport_sockets.tls.handshakers.dynamic_modules.v3.DynamicModuleTlsHandshaker>`.
* As a :ref:`transport socket <envoy_v3_api_msg_extensions.transport_sockets.dynamic_modules.v3.DynamicModuleTransportSocket>`.
* As a :ref:`load balancing policy <envoy_v3_api_msg_extensions.load_balancing_policies.dynamic_modules.v3.DynamicModulesLoadBalancerConfig>`.
* As an :ref:`upstream HTTP TCP bridge <envoy_v3_api_msg_extensions.upstreams.http.dynamic_modules.v3.Config>`.
* As a :ref:`tracer <envoy_v3_api_msg_extensions.tracers.dynamic_modules.v3.DynamicModuleTracer>`.
* As a :ref:`health checker <envoy_v3_api_msg_extensions.health_checkers.dynamic_modules.v3.DynamicModuleHealthCheck>`
  (:ref:`configuration <config_health_checkers_dynamic_modules>`).
* As a :ref:`cluster specifier <envoy_v3_api_msg_extensions.router.cluster_specifiers.dynamic_modules.v3.DynamicModuleClusterSpecifier>`
  (:ref:`configuration <config_http_cluster_specifier_dynamic_modules>`).
* As a :ref:`route specifier <envoy_v3_api_msg_extensions.router.route_specifiers.dynamic_modules.v3.DynamicModuleRouteSpecifier>`
  (:ref:`configuration <config_http_route_specifiers_dynamic_modules>`).
* As a :ref:`DNS resolver <envoy_v3_api_msg_extensions.network.dns_resolver.hickory.v3.HickoryDnsResolverConfig>`
  (:ref:`architecture <arch_overview_dns_resolution>`). The Hickory resolver is implemented as a
  builtin dynamic module; the ABI and SDKs also support custom DNS resolvers.
* As a :ref:`local address selector <envoy_v3_api_msg_extensions.local_address_selectors.dynamic_modules.v3.DynamicModuleLocalAddressSelector>`.

There are a few design goals for the dynamic modules:

1. **Performance**: The dynamic modules should have minimal overhead compared to the built-in C++ extensions. For example, the dynamic modules are able to access HTTP headers as well as body without copying them unlike any other extension mechanisms.
2. **Ease of Use**: The SDK should provide a high-level API that abstracts the details of the Envoy internals.
3. **Flexibility**: The dynamic modules should be able to implement any functionality that can be implemented by the built-in C++ extensions without performance penalty. This is work in progress and many features are not yet available.

Built-in Rust modules
---------------------

Rust dynamic modules linked into the Envoy binary must use ``envoy_rust_static_module`` from
:repo:`dynamic_modules.bzl <source/extensions/dynamic_modules/dynamic_modules.bzl>`, not
``rust_static_library``. The macro links the module and its SDK as always-linked Rust libraries
(rlibs), preserving transitive Rust dependencies so the binary shares one toolchain-provided Rust
runtime. A Rust staticlib bundles its own copy of that runtime and conflicts with other Rust code,
such as the wasmtime engine or another built-in module.

The SDK's intentionally empty ``rust_runtime`` staticlib provides the allocator shim and std
runtime exactly once. It is the only Rust staticlib in the binary; all other Rust code linked
into Envoy, including engines such as wasmtime, must be rlibs. The macro links this shared
runtime without applying the module's symbol-prefix transition so Bazel deduplicates it.

The macro's ``module_name`` must match the name passed to the static module loader. It configures
a separate SDK instance whose exported hooks are named ``<module_name>_envoy_dynamic_module_on_*``.
The SDK's init macros use the same prefix in the module crate. Hand-written ABI hooks must use
``#[export_name = envoy_proxy_dynamic_modules_rust_sdk::__export_name!("envoy_dynamic_module_on_...")]``
instead of ``#[no_mangle]``. Rust handles platform-specific symbol decoration, including the
leading underscore on macOS. Shared modules and ordinary Cargo SDK builds keep unprefixed hook
names by default.

Compatibility
--------------------------

Since a dynamic module is loaded at runtime, it must be ABI-compatible with the
Envoy binary that loads it.

Envoy's dynamic modules have stricter compatibility requirements than Envoy's other extension mechanisms, such as Lua, Wasm or External Processor.
Stabilizing the ABI is challenging due to the way the ABI needs to be tightly coupled to Envoy's internals.

The ABI therefore follows a strict no-breaking-change policy. The rules below are what you can rely
on as a module author. The full version, including the process a contributor must follow when
changing the ABI, is documented at the top of the
:repo:`ABI header <source/extensions/dynamic_modules/abi/abi.h>`.

**Released ABI is frozen.**
Once a function, type or struct in the ABI has shipped in an Envoy release, it never changes. That
covers its name, its signature, its struct layout and enum numbering, and its documented semantics,
including ownership, buffer lifetime, threading constraints, whether a value may be null, and the
meaning of each return value. A module compiled against the old documentation stays correct.

**The ABI grows by addition, not by mutation.**
When an existing function or type needs a different signature or different behavior, a new one is
added alongside it. This is usually the old name with a numeric suffix such as ``_v2`` or ``_v3``.
It can instead be a different descriptive name where the concept itself changed and a suffix would
be misleading. The original keeps working exactly as before.

**Superseded ABI is deprecated for at least four Envoy release cycles.**
The old entity is marked ``@deprecated`` in the ABI header, naming its replacement and the earliest
version it may be removed in, and the corresponding SDK wrappers are deprecated too, so you get a
compile-time warning rather than discovering the removal at runtime. It then keeps working,
unchanged, for at least four Envoy release cycles, roughly one year, before it may be removed.
Removals are announced in the release notes.

**The one exception is ABI that has never been released.**
An entity added to ``main`` since the last release branch was cut is still under development and may
change, be renamed or disappear without notice until the release branch that first contains it is
cut. Only entities that have shipped in a release carry the guarantees above.

As a result, a dynamic module built with the SDK for Envoy version X.Y keeps working with later
Envoy versions, and you have at least four release cycles to migrate away from anything that gets
deprecated. Rebuilding your modules against a recent SDK is still recommended, since new
functionality is only available through newly added ABI entities.

.. note::

  The ``ENVOY_DYNAMIC_MODULES_ABI_VERSION`` string in the ABI header is not part of the policy
  above and is **not** a compatibility gate. It only reflects changes to the header itself, and
  Envoy never strictly validates it. A module reports the value it was built against from
  ``envoy_dynamic_module_on_program_init``, and if that differs from Envoy's own value Envoy logs
  it and loads the module anyway. Neither Envoy nor your module should depend on it.

Module discovery
--------------------------

A dynamic module is referenced by its name as in the :ref:`configuration API  <envoy_v3_api_msg_extensions.dynamic_modules.v3.DynamicModuleConfig>`.
The name is used to search for the shared library file in the search path. The search path is configured by the environment variable
``ENVOY_DYNAMIC_MODULES_SEARCH_PATH``. The actual search path is ``${ENVOY_DYNAMIC_MODULES_SEARCH_PATH}/lib${name}.so``. If
the environment variable is not set, the current working directory is used instead. After searching in the specified search path,
the standard library paths such as ``LD_LIBRARY_PATH`` and ``/usr/lib`` are searched as well following the behavior of ``dlopen(3)``.

For example, when the name ``my_module`` is referenced in the configuration and ``ENVOY_DYNAMIC_MODULES_SEARCH_PATH`` is set to ``/path/to/modules``,
Envoy will first look for ``/path/to/modules/libmy_module.so``, then ``$LD_LIBRARY_PATH/libmy_module.so``, and finally ``/usr/lib/libmy_module.so``, etc.

Safety
--------------------------
The dynamic modules should be used under the assumption that all modules are fully trusted and have the same privilege level as the main Envoy program.
Since these modules run in the same process as Envoy, they can access all memory and resources available to the main process.
This makes it unfeasible to enforce security boundaries between Envoy and the modules, as they share the same address space and permissions.
It is essential that any dynamic module undergo thorough testing and validation before deployment just like any other application code.

Error handling (Rust SDK)
--------------------------
The Rust SDK provides an optional ``CatchUnwind`` wrapper that can be used to wrap
filter implementations. When a wrapped callback panics, the SDK logs the panic payload
and returns a fail-closed default:

* HTTP request-path callbacks send a 500 response and return ``StopIteration``.
* HTTP response-path callbacks reset the stream and return ``StopIteration``.
* Network filter callbacks close the connection and return ``StopIteration``.
* Listener filter callbacks close the socket and return ``StopIteration``.

The SDK always guards each callback at the FFI boundary so a panic can never unwind into
Envoy and corrupt the process, regardless of whether ``CatchUnwind`` is used. The wrapper
adds graceful filter-level teardown on top of that guard. An HTTP filter is also torn down by the
guard without the wrapper, as described below. The affected request or connection is terminated.
Other traffic is unaffected.

For an HTTP filter the guard fails closed without the wrapper. After a request-path, response-path
or asynchronous callback panics, the SDK does not call the filter again and returns the stop status
of each later callback that has one and that the configuration did not disable, and it ends the
stream once. A request-path callback sends a 500 response, unless a local reply was already sent
for the stream, and a response-path or asynchronous callback resets the stream. The filter is not
called again, which includes its stream complete and callout callbacks, so a module that releases
a resource in one of them cannot rely on it after a panic. A panic in a notification callback, such
as a watermark or the local reply callback, is only logged, and the filter keeps running.

Disabling HTTP filter hooks
---------------------------
A module serves every HTTP filter configuration that names it, so it exports each per-stream event
hook once for all of them. A configuration whose filters answer some hooks with ``Continue`` and do
nothing else can disable them with the
``envoy_dynamic_module_callback_http_filter_config_disable_hooks`` callback while Envoy creates the
configuration. Envoy then does not call those hooks for the configuration's filters, and goes on as
if they had returned ``Continue``. The response headers, request and response body, request and
response trailers and stream complete hooks can be disabled. A disabled hook continues its
direction, so a filter that can stop a direction, such as one whose request headers hook waits for
a callout, must not disable that direction's later hooks. A call after the configuration is
created, off the main thread or with a bit Envoy does not define disables nothing and returns
false, and Envoy also reports a call off the main thread as a bug. The Rust SDK exposes it as
``EnvoyHttpFilterConfig::disable_hooks``.

With the wrapper, a panic in an HTTP filter's callout stream complete or reset callback, or in a
downstream watermark callback, resets the stream, unlike the guard alone, which only logs a panic
in a watermark callback. The wrapper schedules the reset rather than resetting from inside the
callback, since a watermark callback runs inside the codec's write of the stream, and a callout
stream complete or reset callback runs before the module's send or reset of the callout returns,
which a watermark callback can make. The next scheduled event of the filter carries it out, so the
wrapper must be the filter that Envoy calls. A status-returning callback that runs a nested
callback that resets the stream or schedules a reset ends the stream itself.

Getting started
--------------------------

We have a dedicated repository for the dynamic module examples to help you get started.
The repository is available at `envoyproxy/dynamic-modules-examples <https://github.com/envoyproxy/dynamic-modules-examples>`_

.. _arch_overview_dynamic_modules_stats:

Statistics
---------------------------

Dynamic-module extension types that receive a factory context emit the following statistics in the shared ``dynamic_modules.`` namespace.
These stats track failures encountered while loading the extension's configuration. Extension points created without a factory context, such
as config validators, resource monitors and the upstream HTTP TCP bridge, cannot emit these shared counters. Each one is tagged with
``config_name``, set to the configured name of the dynamic-module extension instance — for example the
:ref:`filter_name
<envoy_v3_api_field_extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter.filter_name>`
for the HTTP filter, ``transport_socket_name`` for the transport socket, ``lb_policy_name`` for the
load-balancing policy, ``tracer_name`` for the tracer or ``cluster_name`` for the cluster
(``default`` if the extension has no per-instance name, as for the UDP listener filter).

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  module_load_error, Counter, "Total dynamic modules that could not be loaded (missing or invalid module source, ``dlopen`` failure, by-name lookup miss, or a required ABI symbol could not be resolved)."
  config_init_error, Counter, "Total configurations that failed to initialize after the module loaded successfully (the module rejected or failed to parse the supplied configuration)."
  remote_fetch_error, Counter, "Total failures fetching or loading a remote module source, including rejected cache misses when ``nack_on_cache_miss`` is set. Only the HTTP filter supports remote module sources."
  per_route_config_error, Counter, "Total per-route configurations that failed to load or initialize. Only emitted by the HTTP filter."
  memory_limit_error, Counter, "Total loads that failed because the module does not support the memory limit that the :ref:`memory_limit_bytes <envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>` of their configuration requests, or rejected it. Extensions without a factory context, such as config validators, resource monitors, TLS handshakers and data inputs, do not count it."

In addition to the counters above, a module can define its own custom metrics when its extension
type receives a factory context. These are emitted under the configurable :ref:`metrics_namespace
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.metrics_namespace>`
(``dynamicmodulescustom`` by default), separately from the ``dynamic_modules.`` namespace above.

A module that reports its memory through the optional
``envoy_dynamic_module_on_program_get_memory_usage`` event hook also emits the following statistics
in the ``dynamic_modules.memory.`` namespace, whichever extension loads the module, including one
created without a factory context, such as a resource monitor. They start with the first module load
attempt of the server. From then on, Envoy polls every loaded module on a timer of its own at the
:ref:`stats_flush_interval
<envoy_v3_api_field_config.bootstrap.v3.Bootstrap.stats_flush_interval>` of the bootstrap
configuration, 5 seconds by default, also when stats are flushed on admin requests.

Each statistic is tagged with ``module_name``, which the first load of a module sets to its
configured :ref:`name <envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.name>`,
or else to its file name without the ``lib`` prefix and its extension, and sums the loaded
modules whose names give the same tag. Setting ``name`` keeps the series stable when the module
file changes. A remote module without a ``name`` gets a series for each SHA-256, since its cached
file is named after it. A module built with the Rust SDK reports these statistics once it passes a
``MemoryUsageSource``, such as its ``TrackingAllocator``, to ``memory::report_memory_usage``. A
``TrackingAllocator`` reports after its first allocation.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  reserved_bytes, Gauge, "Bytes that the module has reserved for its allocations, which its memory limit caps. This includes the memory that its allocator holds in reserve, such as the idle credit of each thread in the Rust SDK's ``TrackingAllocator``, up to two batches of 64 KiB per active thread without a limit. It returns to 0 when no loaded object holds the module, even if the module stays resident."
  refused_allocations, Counter, "Total allocations that the module refused under its memory limit since the process first loaded it."
  limit_bytes, Gauge, "The memory limit that Envoy applied to the module from :ref:`memory_limit_bytes <envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>`, or 0 when Envoy applied none. A limit that the module sets by itself is not reflected. Modules whose names give the same tag report the sum of their limits, or 0 when any of them has none. Like ``reserved_bytes``, it is only reported for a module that reports its memory."

The :ref:`memory_limit_bytes
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>` field
requests a memory limit that the allocator of the module enforces. Each configuration that loads a
module requests its own limit for as long as Envoy keeps it, and the module enforces the strictest
limit that these configurations request, which Envoy passes through the optional
``envoy_dynamic_module_on_program_set_memory_limit`` event hook whenever it changes. A configuration
that requests a stricter limit applies it before its extension uses the module, so a valid update
that lowers the limit takes effect while the old configuration drains. A configuration that Envoy
rejects or removes takes its request with it, so the limit returns to the strictest remaining
request, and Envoy removes the limit when no configuration requests one. Envoy never removes a limit
that the module set by itself.

A load whose configuration requests a stricter limit fails, and ``memory_limit_error`` above counts
it, when the module does not implement the hook or rejects the limit, for example because it already
holds more memory. A synchronous load, including from a cached remote module, then rejects the
configuration, while a module fetched asynchronously leaves its extension uninstalled like a failed
fetch. A module built with the Rust SDK enforces the limit once it passes its ``TrackingAllocator``
to ``memory::report_memory_usage``. The idle credit of its threads counts against the limit, so set
the limit with headroom above the memory that the module uses. A refused allocation aborts the
process unless the module allocates with a fallible API such as ``Vec::try_reserve``, so shed load
before the module reaches its limit.

.. _arch_overview_dynamic_modules_memory:

Memory accounting and limits
----------------------------

A module shares the address space of Envoy, so Envoy cannot measure the memory of a module by
itself. The module counts its own allocations, reports them to Envoy, and enforces the limit that
its configuration requests with :ref:`memory_limit_bytes
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>`. Envoy
turns the reports into the :ref:`memory statistics <arch_overview_dynamic_modules_stats>` and into
the pressure of a :ref:`dynamic module resource monitor <config_overload_manager_dynamic_modules>`,
which load shed points act on.

What each SDK counts
^^^^^^^^^^^^^^^^^^^^

* The Rust SDK's ``TrackingAllocator`` counts every allocation made through the module's global
  allocator, by the size that it requests, plus the credit that each thread has reserved for its
  next allocations. It misses memory that a linked C library takes with ``malloc``, memory that
  the module maps directly with ``mmap``, and the overhead of the allocator underneath it.
* The C++ SDK's memory tracking library replaces the module's global ``operator new`` and
  ``operator delete``, counts the usable size of each allocation with the same per-thread credit,
  and also misses direct ``malloc`` and ``mmap`` calls.
* The Go SDK's ``memory`` package reports the memory that the Go runtime of the module holds, its
  total minus what it has released to the operating system, and enforces no limit, so a
  configuration that requests one for a Go module is rejected.

Envoy never counts the memory that it holds on behalf of a module toward that module, such as
buffered request and response bodies, headers and filter state. The :ref:`fixed heap monitor
<envoy_v3_api_msg_extensions.resource_monitors.fixed_heap.v3.FixedHeapConfig>`, which measures the
heap of the whole process, covers that memory.

The ``TrackingAllocator`` gives each thread credit in batches. A batch is 1/8192 of the limit,
between 1 KiB and 64 KiB, or 64 KiB without a limit. Each active thread holds at most two batches,
so ``reserved_bytes`` exceeds the bytes that the module holds by at most two batches per active
thread. The limit applies to the reserved bytes, so the allocator can refuse an allocation while
the bytes the module holds are below the limit by the same amount. For example, under a 1 GiB limit
the batch is 64 KiB, so 17 threads that allocate in the module hold at most 2.125 MiB of idle
credit. Up to 256 threads hold credit of their own, and any further thread counts straight in the
shared pool, which adds no error.

Limits from several configurations
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Each configuration that loads a module can request a limit, and the module's limit is the strictest
limit that a live configuration requests. A configuration that Envoy rejects or removes takes its
request with it, so a rejected update never changes the limit. When no live configuration requests
a limit, Envoy removes the limit that it set. A module can still set a limit of its own, which
``dynamic_modules.memory.limit_bytes`` does not show, since that gauge reports only the limit that
Envoy applied.

Sizing the soft threshold and the hard limit
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

Shed load at a soft threshold, and keep the hard limit as a backstop.

* Monitor the module with a dynamic module resource monitor that sets :ref:`memory_usage
  <envoy_v3_api_field_extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor.memory_usage>`.
  Its pressure is the module's reserved bytes divided by its heap size, which defaults to the limit
  that the monitor's own configuration requests. The allocator compares the same reserved bytes
  with the limit, so the module starts to refuse allocations as the pressure nears 1. When another
  configuration requests a stricter limit, set the monitor's :ref:`max_heap_size_bytes
  <envoy_v3_api_field_extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor.MemoryUsage.max_heap_size_bytes>`
  to that limit.
* Add a :ref:`load shed point <config_overload_manager_load_shed_points>` with a trigger on the
  monitor at the soft threshold. A custom point that the module's filter looks up by name and checks
  before it starts work that allocates sheds only that module's work. A :ref:`scaled trigger
  <envoy_v3_api_msg_config.overload.v3.ScaledTrigger>` sheds a growing share of the work between its
  two thresholds, which is smoother than a threshold trigger that sheds all of it at once.
* Keep the hard limit above the saturation threshold, with headroom for the work that Envoy already
  admitted, which keeps allocating after shedding starts, and for the idle credit of every thread.
* A Rust module that allocates with an infallible API, such as ``Vec::push`` or ``Box::new``,
  aborts Envoy when the hard limit refuses an allocation. Only an allocation through a fallible
  API, such as ``Vec::try_reserve``, survives a refusal. The hard limit bounds a leak or a runaway
  request. It is not the mechanism that sheds load.

The following configuration requests a 1 GiB limit from both the HTTP filter and the monitor of
``my_module``. The module's filter checks the ``my_module.start_work`` load shed point, which sheds a growing
share of new work from 70% of the limit and all of it from 85%, and leaves about 150 MiB for the
work in flight.

.. code-block:: yaml

  overload_manager:
    resource_monitors:
    - name: "my_module_memory"
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.resource_monitors.dynamic_modules.v3.DynamicModuleResourceMonitor
        dynamic_module_config:
          name: "my_module"
          memory_limit_bytes: 1073741824
        memory_usage: {}
    loadshed_points:
    - name: "my_module.start_work"
      triggers:
      - name: "my_module_memory"
        scaled:
          scaling_threshold: 0.7
          saturation_threshold: 0.85

  # In the HTTP filter chain of a listener.
  http_filters:
  - name: "envoy.filters.http.dynamic_modules"
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.filters.http.dynamic_modules.v3.DynamicModuleFilter
      dynamic_module_config:
        name: "my_module"
        memory_limit_bytes: 1073741824
      filter_name: "my_filter"

What to monitor
^^^^^^^^^^^^^^^

* Graph ``dynamic_modules.memory.reserved_bytes`` against ``dynamic_modules.memory.limit_bytes``
  for each ``module_name``. Envoy refreshes both at the stats flush interval.
* Graph the monitor's ``overload.<resource>.pressure``, here ``overload.my_module_memory.pressure``,
  which is a percentage of the heap size.
* Graph the load shed point's ``overload.<name>.shed_load_count``, here
  ``overload.my_module.start_work.shed_load_count``, and alert when it keeps growing, since the
  module is then shedding work.
* Alert on any increase of ``dynamic_modules.memory.refused_allocations``, which means that the
  soft threshold did not act in time. A Rust module that aborts Envoy on a refusal never shows it,
  so also look for the message that the Rust SDK writes to the standard error on the first refusal.
* Alert on ``dynamic_modules.memory_limit_error``, which counts the loads that failed because the
  module does not support or accept the requested limit.

Logging
---------------------------

When a dynamic module cannot be loaded, Envoy emits an error log on the ``dynamic_modules`` logger
with the form ``Unable to load dynamic module <module>: <reason>``. This is logged from the module
loader itself, so it is emitted for every extension type, including extension points that have no
factory context and therefore cannot increment the ``module_load_error`` counter. It is also the
only signal when a module referenced from the bootstrap configuration fails to load, because Envoy
exits before its statistics can be scraped.

Secrets
---------------------------

An HTTP filter module can subscribe to :ref:`generic secrets <envoy_v3_api_msg_extensions.transport_sockets.tls.v3.GenericSecret>`
rather than carrying credentials in its own configuration, so that secrets stay out of the module
configuration and are rotated by Envoy.

A subscription is created while the filter configuration is being loaded, and is identified by a
name plus an optional :ref:`ConfigSource <envoy_v3_api_msg_config.core.v3.ConfigSource>`, serialized
as JSON, that the module passes to Envoy:

* Without a config source, the name refers to a secret in :ref:`static_resources.secrets
  <envoy_v3_api_field_config.bootstrap.v3.Bootstrap.StaticResources.secrets>`.
* With a config source, the name is the resource requested over :ref:`SDS <config_secret_discovery_service>`.
  Identical subscriptions are shared across filters, and the value the module reads is updated
  whenever the SDS server pushes a new version. On the downstream HTTP filter chain the subscription
  also participates in initialization, so the listener does not start serving until the secret has
  been delivered.

Reading a secret returns the value for the current worker thread, so a rotation is transparent to
the module. The returned bytes are owned by Envoy and are only valid for the duration of the event
hook, so a module that needs to retain a secret must copy it.
