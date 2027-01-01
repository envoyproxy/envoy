Fixed the PROXY protocol v2 header writer taking the first byte of an empty TLV value, which is
undefined behavior. A zero-length TLV, as the listener filter keeps for a pass-through TLV of
length 0 and tcp_proxy keeps for an empty formatter value, is now written as its type and a zero
length with no value bytes.
