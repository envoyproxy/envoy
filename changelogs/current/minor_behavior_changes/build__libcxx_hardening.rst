Linux builds that use libc++ now enable its fast hardening mode, so that an out-of-bounds access through containers and views such as
``std::vector``, ``std::string_view`` and ``std::span`` stops the process instead of reading or writing out of bounds. To opt out,
build with ``--cxxopt=-U_LIBCPP_HARDENING_MODE``. Envoy's crash handler now also handles ``SIGTRAP``, which such a failed check
raises on AArch64.
