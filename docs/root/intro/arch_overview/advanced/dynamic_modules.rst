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

Error handling (C++ SDK)
--------------------------
The C++ SDK catches every exception that a callback throws at the ABI boundary and logs it, so an
exception never unwinds into Envoy. It logs a ``std::bad_alloc`` only the first, second, fourth and
each later power of two times, and logs every ``std::bad_array_new_length``. An HTTP filter fails
closed much as the Rust SDK guard does.
After a request-path, response-path or asynchronous callback throws, the SDK does not call the
filter again and returns the stop status of each later callback that has one and that the
configuration did not disable, and it ends the stream once. A request-path callback sends a 500
response with the response code details ``dynamic_module_filter_exception``, unless the filter sent
its own local reply, which it then keeps, and a response-path or asynchronous callback resets the
stream. The SDK never calls the filter's stream complete or callout callbacks after an exception, so
a resource that one of them releases is released in ``onDestroy`` or the filter's destructor
instead, which still run. An exception in a notification callback, such as a watermark or the local
reply callback, is only logged, and the filter keeps running.

A callback that runs inside a notification callback, such as a callout stream callback when the
module resets that stream from it, cannot end the stream from there when it throws. Inside a
watermark callback of one of the module's filters, Envoy walks the stream's watermark callbacks, so
the SDK ends the stream from a scheduled event instead. Inside the local reply callback, the dynamic
modules filter drops a reset or a reply, so the SDK answers the local reply with a reset, unless the
filter sent that reply itself and its local reply callback did not ask for a reset.

Getting started
--------------------------

We have a dedicated repository for the dynamic module examples to help you get started.
The repository is available at `envoyproxy/dynamic-modules-examples <https://github.com/envoyproxy/dynamic-modules-examples>`_

.. _arch_overview_dynamic_modules_stats:

Statistics
---------------------------

Dynamic-module extension types that receive a factory context emit the following statistics in the shared ``dynamic_modules.`` namespace.
These stats track failures encountered while loading the extension's configuration. Config validators, resource monitors, TLS handshakers
and data inputs load their module without a factory context and cannot emit these shared counters. The upstream HTTP TCP bridge loads its
module without one too, and counts only ``memory_limit_error``. Each one is tagged with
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
  remote_fetch_error, Counter, "Total failures fetching or loading a remote module source, including rejected cache misses when ``nack_on_cache_miss`` is set and remote sources that an extension rejects. Only the HTTP filter supports remote module sources."
  per_route_config_error, Counter, "Total per-route configurations that failed to load or initialize, except for a memory limit that the module does not accept, which ``memory_limit_error`` counts. Only emitted by the HTTP filter."
  memory_limit_error, Counter, "Total loads that failed because the module does not support the memory limit that the :ref:`memory_limit_bytes <envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>` of their configuration requests, or rejected it. Extensions without a factory context, such as config validators, resource monitors, TLS handshakers and data inputs, do not count it."

In addition to the counters above, a module can define its own custom metrics when its extension
type receives a factory context. These are emitted under the configurable :ref:`metrics_namespace
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.metrics_namespace>`
(``dynamicmodulescustom`` by default), separately from the ``dynamic_modules.`` namespace above.

A module that reports its memory through the optional
``envoy_dynamic_module_on_program_get_memory_usage`` event hook also emits the following statistics
in the ``dynamic_modules.memory.`` namespace, whichever extension loads the module, including one
created without a factory context, such as a resource monitor. They start with the first module load
attempt on the main thread of the server. From then on, Envoy polls every loaded module on a timer
of its own at the :ref:`stats_flush_interval
<envoy_v3_api_field_config.bootstrap.v3.Bootstrap.stats_flush_interval>` of the bootstrap
configuration, or every 5 seconds when it is not set. When stats are flushed only on admin
requests, an admin request reads the values of the last poll.

Each statistic is tagged with ``module_name``, which a load that holds a module that no other load
holds sets to its configured
:ref:`name <envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.name>`,
or else to its file name without the ``lib`` prefix and its extension, and sums the loaded
modules whose names give the same tag. Setting ``name`` keeps the series stable when the module
file changes. A remote module without a ``name`` gets a series for each SHA-256, since its cached
file is named after it. A module built with the Rust SDK reports these statistics once it passes a
``MemoryUsageSource``, such as its ``TrackingAllocator``, to ``memory::report_memory_usage``. A
``TrackingAllocator`` reports after its first allocation.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  reserved_bytes, Gauge, "Bytes that the module has reserved for its allocations, which its memory limit caps. This includes the memory that its allocator holds in reserve, such as the idle credit of the Rust SDK's ``TrackingAllocator``, up to two batches of 64 KiB in each of its 256 thread slots without a limit, which a slot keeps after its thread exits. It returns to 0 when none of the loaded objects of the module reports its memory, such as when no loaded object holds the module, even if the module stays resident."
  refused_allocations, Counter, "Total allocations that the module refused under its memory limit while Envoy held it."
  limit_bytes, Gauge, "The memory limit that Envoy applied to the module from :ref:`memory_limit_bytes <envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>`, or 0 when Envoy applied none. A limit that the module sets by itself is not reflected. A limit that the module refused to remove is reported while any configuration loads the module, and the gauge reads 0 while none does. Modules whose names give the same tag report the sum of their limits, or 0 when any of them has none. It is reported for a module that reports its memory or that Envoy applied a limit to."

The :ref:`memory_limit_bytes
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.memory_limit_bytes>` field
requests a memory limit that the allocator of the module enforces. Each configuration that loads a
module requests its own limit for as long as Envoy keeps it, and the module enforces the strictest
limit that these configurations request, which Envoy passes through the optional
``envoy_dynamic_module_on_program_set_memory_limit`` event hook whenever it changes. A configuration
that requests a stricter limit applies it before its extension uses the module, so a valid update
that lowers the limit takes effect while the old configuration drains. A configuration that Envoy
rejects or removes takes its request with it, so the limit returns to the strictest remaining
request, and Envoy removes the limit when no configuration requests one. Envoy keeps the most recent
dynamic module TLS handshaker configuration, and so its request, until another dynamic module TLS
handshaker configuration replaces it, including one that fails to load. A module that refuses to
raise its limit keeps it, which Envoy logs, until a later release retries the raise or a request
stricter than the kept limit lowers it, and a module that refuses to remove its limit keeps it until
the next configuration that requests a limit. Envoy passes the removal only after it set a limit. A
module that also sets a limit of its own on the same allocator has it overwritten when Envoy sets
one and cleared when Envoy removes it, so a module does not set its own limit when its
configurations set ``memory_limit_bytes``.

A load whose configuration requests a stricter limit fails, and ``memory_limit_error`` above counts
it, when the module does not implement the hook or rejects the limit, for example because it already
holds more memory. A synchronous load, including from a cached remote module, then rejects the
configuration, except that a TLS handshaker, which cannot reject its configuration, closes the
connections that it would serve. A module fetched asynchronously instead leaves its extension
uninstalled like a failed fetch, which counts only ``memory_limit_error`` and not
``remote_fetch_error``. A configuration applies a stricter limit when Envoy creates it, so a
configuration that is still warming, or that Envoy rejects later for another reason, enforces its
limit on live traffic until Envoy destroys it. A module built with the Rust SDK enforces the limit
once it passes the ``TrackingAllocator`` that is its global allocator to
``memory::report_memory_usage``, and a ``TrackingAllocator`` that has counted no allocation, such as
one that is not its global allocator, refuses the limit. The idle credit of its threads counts
against the limit, so set the limit with headroom above the memory that the module uses. A refused
allocation aborts the process unless the module allocates with a fallible API such as
``Vec::try_reserve``, so shed load before the module reaches its limit.

A module built with the C++ SDK reports these statistics and enforces the limit when it links
``//source/extensions/dynamic_modules/sdk/cpp:memory_tracking``. The library replaces the global
``operator new`` and ``operator delete`` of the module and implements both event hooks, and a module
that does not link it implements neither. Envoy looks the hooks up through the handle of the module,
which also finds them in a shared object that the module depends on, so a shared object that a
module depends on does not link the library. The module must reach that ``operator new`` and its own
vtables even when Envoy exports its own, so the library links the module with ``-Wl,-Bsymbolic``,
along with ``-Wl,-z,nodelete``, ``-ldl`` and ``-pthread``. A module built outside Bazel passes
``-Wl,-Bsymbolic``, ``-ldl`` and ``-pthread`` itself, and the library keeps the module loaded
without ``-Wl,-z,nodelete`` too. A module that lacks ``-Wl,-Bsymbolic``, that cannot keep itself
loaded, or that reaches another ``operator new`` or a C++ standard library outside itself such as a
shared one, reports no memory and rejects every limit, since nothing would enforce it, and logs an
error saying so when it loads. The module must therefore be a shared object that links the C++
standard library and every C++ library that it uses statically. While a module that links the
library is :ref:`loaded globally
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.load_globally>`, every module
that links it rejects a stricter limit, since the modules loaded after it bind its ``operator new``,
``operator delete`` and template instantiations and so allocate against its limit and count in its
``reserved_bytes``, and it still takes a looser limit and the removal of one. Such a module stays
loaded globally until Envoy restarts, since the library keeps it loaded. A module loaded globally
that depends on a module loaded locally moves that one into the global scope too, and a limit that
the one loaded locally accepted before stays in force, so such a dependency is not supported. A
module that does not export the symbol ``envoy_dynamic_module_cpp_memory_tracking``, which a version
script can hide, tracks nothing and rejects every limit, since the library could not see it in the
global scope, and logs why when it loads. The library cannot tell when a C++ library that the module
uses is shared, and then miscounts that library's allocations without an error. The library works
only on Linux, and keeps the module loaded as if :ref:`do_not_close
<envoy_v3_api_field_extensions.dynamic_modules.v3.DynamicModuleConfig.do_not_close>` were set, since
exiting threads run its code, so a new file at the same path loads only after a restart, and each
such module keeps one of the process's thread-specific data keys.

The library counts the usable size of every allocation made through ``operator new``, and
``reserved_bytes`` also counts the credit that the threads of the module hold in reserve, at most
two batches of up to 64 KiB per thread slot, since the limit is checked against that sum, and a
thread that exits returns its credit. A batch is 1/8192 of the limit, between 1 KiB and 64 KiB, and
the library keeps 256 thread slots, so once each thread has freed memory under a limit, the idle
credit is at most 32 MiB, at most a sixteenth of a limit of 8 MiB or more, and at most 512 KiB under
a smaller limit. Set the limit that much above what the module uses. An allocation whose usable size
is above two batches, which is 1/4096 of the limit, between 2 KiB and 128 KiB, takes its credit from
the pool that every thread shares and returns it on its free, each an atomic operation on one cache
line that every thread contends on, so under a limit below 64 MiB an allocation of 16 KiB does.
Before a limit is set, each live thread can hold up to two batches of 64 KiB, so a first limit set
on a module that already runs needs up to 128 KiB more per live thread. It does not count memory
that C libraries allocate with ``malloc``, memory that the module maps with ``mmap``, or memory that
Envoy holds for the module. Apart from the rules above for modules loaded globally, a module accepts
a limit at or above the current one, the removal of the limit, and a stricter limit when the
reserved bytes fit under it. While a stricter limit takes effect, an allocation made under the
previous one can hold the reserved bytes above it for a moment, which can refuse an allocation that
fits.

A refused allocation throws ``std::bad_alloc``, or returns null from a ``std::nothrow`` form. An
event hook that does not catch the exception fails as it does on any other exception, as the C++
SDK's error handling above describes, so a request headers hook of an HTTP filter that a refusal
fails answers with a 500 reply unless the filter sent its own local reply. A refusal while a network
or listener filter is created closes the connection. A network or listener filter hook that a
refusal fails later returns its stop status for that event, so the connection stalls until a later
hook continues or closes it, the peer closes it, or a timeout such as the listener filter timeout
fires, which a network filter does not have of its own. The SDK logs the first, second, fourth and
each later power of two ``std::bad_alloc`` that its hooks catch, and every
``std::bad_array_new_length``. A refused allocation in a destructor, in a ``noexcept`` function or
on a thread that the module owns terminates the process, so such code does not allocate, or
allocates only with a ``std::nothrow`` form and checks for null, which the standard containers do
not do. The library logs the first refusal under each limit, and counts an allocation that the new
handler satisfies as no refusal.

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
