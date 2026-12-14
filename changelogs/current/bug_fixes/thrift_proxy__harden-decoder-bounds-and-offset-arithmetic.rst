Fixed integer narrowing and 32-bit offset wraparound edge cases in the Thrift header transport,
compact protocol, and binary protocol decoders so out-of-range varint field IDs, header lengths,
and frame offsets consistently raise an ``EnvoyException`` instead of silently truncating.
