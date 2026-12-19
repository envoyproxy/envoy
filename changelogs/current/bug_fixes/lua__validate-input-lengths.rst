Fixed the Lua filter to validate the length arguments of ``verifySignature()`` and
``importPublicKey()``. A negative, non-finite or out-of-range length, or one longer than its string,
now raises a script error instead of reading past the end of the string. The ``httpCall()`` timeout
must again fit in a 32-bit signed integer. Header names and values passed to the header map methods,
``httpCall()`` and ``respond()`` are truncated at the first NUL byte again, as they were before
these functions switched to reading the full Lua string.
