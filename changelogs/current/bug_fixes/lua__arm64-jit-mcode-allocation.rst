Updated LuaJIT to ``b82d612``. On arm64, with many active Lua VMs, the previous LuaJIT could
repeatedly fail to allocate JIT machine code near its own code in the Envoy binary, causing high
system CPU and request latency. The new LuaJIT can allocate machine code farther away when that
happens. The update also raises LuaJIT's default machine code limit per VM from 512 KiB to 2 MiB and
adds some LuaJIT 3.0 syntax extensions.
