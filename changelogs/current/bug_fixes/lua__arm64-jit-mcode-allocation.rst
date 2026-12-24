Updated LuaJIT to ``b82d612`` to fix high system CPU on arm64 when Lua filters are in use. The
previous LuaJIT placed all JIT machine code within about 62 MiB of its own code in the Envoy binary.
With enough Lua filters and worker threads that space ran out, and each later trace compile probed
``mmap``/``munmap`` and then flushed every compiled trace. The new LuaJIT can place machine code
outside that range (LuaJIT `#285 <https://github.com/LuaJIT/LuaJIT/issues/285>`_). x86_64 was not
affected.
