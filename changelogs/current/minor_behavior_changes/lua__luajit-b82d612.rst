Updating LuaJIT changes some Lua script behaviour. ``string.format`` with ``%f``, ``%e`` and ``%g``
and ``tostring()`` now round an exact decimal tie to even, so ``string.format("%.0f", 2.5)`` returns
``2`` instead of ``3``. A script whose first line starts with ``#`` is no longer accepted unless that
line starts with ``#!``. The default maximum JIT machine code per Lua VM rises from 512 KiB to
2 MiB; calling ``jit.opt.start("maxmcode=512")`` at the top of a script restores the old limit.
LuaJIT also adds some syntax extensions backported from LuaJIT 3.0.
